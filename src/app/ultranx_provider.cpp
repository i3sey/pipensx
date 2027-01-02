#include "ultranx_provider.hpp"
#include "nx_file_types.hpp"

#include <algorithm>
#include <cctype>

namespace pipensx {
namespace {

std::string sanitizeFilenameBase(const std::string& raw,
                                 const std::string& titleId) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            out.push_back(' ');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    // Collapse trailing/leading spaces.
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.empty())
        return titleId;
    if (out.size() > 80)
        out.resize(80);
    return out;
}

std::string normalizeExt(const std::string& ext) {
    std::string out;
    for (unsigned char c : ext) {
        if (std::isalnum(c))
            out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out.empty() ? std::string("nsz") : out;
}

UltraNxCredentials decodeOrEmpty(const std::string& encoded) {
    UltraNxCredentials creds;
    decodeUltraNxCredential(encoded, creds);
    return creds;
}

} // namespace

std::vector<DebridFile> buildUltraNxFiles(const UltraNxGameFiles& game,
                                          const std::string& fallbackName) {
    std::vector<DebridFile> files;
    const std::string baseName = sanitizeFilenameBase(
        !game.name.empty() ? game.name : fallbackName, game.titleId);

    if (game.hasBase) {
        DebridFile df;
        df.id = "base";
        df.path = baseName + " [" + game.titleId + "][v0]." +
                  normalizeExt(game.baseExtension);
        df.bytes = game.baseSize;
        files.push_back(std::move(df));
    }

    if (game.hasUpdate) {
        DebridFile df;
        df.id = "update";
        const std::string ver =
            game.updateVersion.empty() ? "update" : game.updateVersion;
        df.path = baseName + " [" + game.titleId + "][" + ver + "]." +
                  normalizeExt(game.updateExtension);
        df.bytes = game.updateSize;
        files.push_back(std::move(df));
    }

    for (size_t i = 0; i < game.dlcs.size(); ++i) {
        const auto& dlc = game.dlcs[i];
        if (dlc.resourceId.empty())
            continue;
        DebridFile df;
        df.id = dlc.resourceId;
        if (!dlc.name.empty()) {
            df.path = dlc.name;
        } else {
            df.path = baseName + " [DLC " + std::to_string(i + 1) + "]." +
                      normalizeExt(dlc.extension);
        }
        df.bytes = dlc.size;
        files.push_back(std::move(df));
    }

    for (size_t i = 0; i < game.mods.size(); ++i) {
        const auto& mod = game.mods[i];
        if (mod.resourceId.empty())
            continue;
        DebridFile df;
        df.id = mod.resourceId;
        if (!mod.name.empty()) {
            df.path = mod.name;
        } else {
            df.path = baseName + " [Mod " + std::to_string(i + 1) + "]." +
                      normalizeExt(mod.extension);
        }
        df.bytes = mod.size;
        files.push_back(std::move(df));
    }
    return files;
}

UltraNxFileRole classifyUltraNxFile(const DebridFile& file) {
    if (file.id == "base")
        return UltraNxFileRole::Base;
    if (file.id == "update")
        return UltraNxFileRole::Update;
    if (file.id.compare(0, 4, "mod-") == 0 || isMspModName(file.path)) {
        if (isMspModName(file.path))
            return UltraNxFileRole::ModMsp;
        if (isPackageName(file.path))
            return UltraNxFileRole::ModPatchPackage;
        return UltraNxFileRole::ModPlainDownload;
    }
    return UltraNxFileRole::Dlc;
}

std::vector<uint8_t> buildUltraNxDefaultActions(
    const std::vector<DebridFile>& files, uint8_t selectedAction,
    uint8_t skipAction) {
    std::vector<uint8_t> actions(files.size(), skipAction);
    bool anySelected = false;
    for (size_t i = 0; i < files.size(); ++i) {
        const UltraNxFileRole role = classifyUltraNxFile(files[i]);
        if (role == UltraNxFileRole::Base || role == UltraNxFileRole::Update) {
            actions[i] = selectedAction;
            anySelected = true;
        }
    }
    if (!anySelected) {
        for (size_t i = 0; i < files.size(); ++i) {
            const UltraNxFileRole role = classifyUltraNxFile(files[i]);
            if (role != UltraNxFileRole::ModMsp &&
                role != UltraNxFileRole::ModPatchPackage &&
                role != UltraNxFileRole::ModPlainDownload) {
                actions[i] = selectedAction;
                anySelected = true;
            }
        }
    }
    if (!anySelected) {
        std::fill(actions.begin(), actions.end(), selectedAction);
    }
    return actions;
}

std::vector<bool> buildUltraNxPickerInitialSelection(
    const std::vector<DebridFile>& files, bool gameInstalled) {
    std::vector<bool> selected(files.size(), false);
    if (gameInstalled || files.empty())
        return selected;
    const std::vector<uint8_t> defaults =
        buildUltraNxDefaultActions(files, 1, 0);
    for (size_t i = 0; i < files.size(); ++i)
        selected[i] = defaults[i] != 0;
    return selected;
}

void toggleUltraNxPickerRow(const std::vector<DebridFile>& files,
                            std::vector<bool>& selected, size_t row) {
    if (row >= files.size() || row >= selected.size())
        return;
    const bool next = !selected[row];
    selected[row] = next;
    if (!next)
        return;
    const UltraNxFileRole role = classifyUltraNxFile(files[row]);
    if (role == UltraNxFileRole::ModPatchPackage) {
        for (size_t i = 0; i < files.size(); ++i) {
            if (i == row)
                continue;
            const UltraNxFileRole other = classifyUltraNxFile(files[i]);
            if (other == UltraNxFileRole::Update ||
                other == UltraNxFileRole::ModPatchPackage) {
                selected[i] = false;
            }
        }
    } else if (role == UltraNxFileRole::Update) {
        for (size_t i = 0; i < files.size(); ++i) {
            if (i == row)
                continue;
            if (classifyUltraNxFile(files[i]) == UltraNxFileRole::ModPatchPackage)
                selected[i] = false;
        }
    }
}

std::vector<uint8_t> buildUltraNxSelectionActions(
    const std::vector<DebridFile>& files, const std::vector<bool>& selected,
    TransferMode requestedMode, TransferMode& effectiveModeOut,
    uint32_t& packageCountOut) {
    std::vector<uint8_t> actions(
        files.size(), static_cast<uint8_t>(FileAction::Skip));
    packageCountOut = 0;
    const size_t n = std::min(files.size(), selected.size());
    if (requestedMode == TransferMode::DownloadOnly) {
        for (size_t i = 0; i < n; ++i) {
            if (selected[i])
                actions[i] = static_cast<uint8_t>(FileAction::Download);
        }
        effectiveModeOut = TransferMode::DownloadOnly;
        return actions;
    }
    for (size_t i = 0; i < n; ++i) {
        if (!selected[i])
            continue;
        const UltraNxFileRole role = classifyUltraNxFile(files[i]);
        if (role == UltraNxFileRole::ModPlainDownload) {
            actions[i] = static_cast<uint8_t>(FileAction::Download);
        } else {
            actions[i] = static_cast<uint8_t>(FileAction::Install);
            ++packageCountOut;
        }
    }
    effectiveModeOut = packageCountOut > 0 ? TransferMode::StreamInstall
                                           : TransferMode::DownloadOnly;
    return actions;
}

UltraNxProvider::UltraNxProvider(UltraNxCredentials creds,
                                 UltraNxTransport transport,
                                 UltraNxAuthInvalidCallback onAuthInvalid)
    : client_(std::move(creds), std::move(transport),
              std::move(onAuthInvalid)) {}

UltraNxProvider::UltraNxProvider(const std::string& encodedCreds,
                                 UltraNxTransport transport,
                                 UltraNxAuthInvalidCallback onAuthInvalid)
    : client_(decodeOrEmpty(encodedCreds), std::move(transport),
              std::move(onAuthInvalid)) {}

bool UltraNxProvider::validate(std::string& error) {
    return client_.ensureAuthenticated(error);
}

bool UltraNxProvider::createFromMagnet(const std::string& /*magnet*/,
                                       std::string& /*id*/,
                                       std::string& error) {
    error = "notUltraNX does not use torrent magnets.";
    return false;
}

bool UltraNxProvider::createFromFile(const std::string& /*torrentPath*/,
                                     std::string& /*id*/,
                                     std::string& error) {
    error = "notUltraNX does not use torrent files.";
    return false;
}

bool UltraNxProvider::fetchInfo(const std::string& id, DebridInfo& out,
                                std::string& error) {
    UltraNxGameFiles game;
    if (!client_.fetchGame(id, game, error))
        return false;
    out = DebridInfo{};
    out.name = !game.name.empty() ? game.name : game.titleId;
    out.progress = 1.0;
    out.rawState = "ready";
    out.files = buildUltraNxFiles(game);
    uint64_t total = 0;
    for (const auto& f : out.files)
        total += f.bytes;
    out.bytes = total;
    out.phase = out.files.empty() ? DebridInfo::Phase::Failed
                                  : DebridInfo::Phase::Ready;
    return true;
}

bool UltraNxProvider::selectFiles(const std::string& /*id*/,
                                  const std::vector<std::string>& /*fileIds*/,
                                  std::string& /*error*/) {
    return true;
}

bool UltraNxProvider::resolveDownloadUrl(const std::string& id,
                                         const DebridInfo& /*info*/,
                                         size_t /*kthSelected*/,
                                         const DebridFile& file,
                                         std::string& url,
                                         std::string& error) {
    return client_.resolveDownloadUrl(id, file.id, url, error);
}

bool UltraNxProvider::remove(const std::string& /*id*/,
                             std::string& /*error*/) {
    return true;
}

} // namespace pipensx
