#include "app/eshop_override_service.hpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

namespace {

void writeFile(const fs::path& p, const std::string& data) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    assert(out.good());
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    assert(out.good());
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    assert(in.good());
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

void testPureHelpers() {
    assert(pipensx::eshopTargetTitleIdForHosMajor(22) == "0100000000001042");
    assert(pipensx::eshopTargetTitleIdForHosMajor(23) == "0100000000001042");
    assert(pipensx::eshopTargetTitleIdForHosMajor(21) == "010000000000100B");
    assert(pipensx::eshopTargetTitleIdForHosMajor(19) == "010000000000100B");

    assert(pipensx::eshopBundledPathForHosMajor(22) ==
           "eshop-override/exefs-1042.nsp");
    assert(pipensx::eshopBundledPathForHosMajor(21) ==
           "eshop-override/exefs-100b.nsp");

    assert(pipensx::eshopConfigHasEscapeKey(
        "[override_config]\noverride_key=!R\n"));
    assert(pipensx::eshopConfigHasEscapeKey(
        "; comment\n[override_config]\noverride_key = !r\n"));
    assert(!pipensx::eshopConfigHasEscapeKey(
        "[hbl_config]\noverride_key=!R\n"));
    assert(!pipensx::eshopConfigHasEscapeKey(
        "[override_config]\noverride_key=R\n"));

    const char* argvNone[] = {"sdmc:/switch/pipensx/pipensx.nro"};
    assert(!pipensx::parseEshopModeFlag(1, argvNone));
    const char* argvOther[] = {"sdmc:/switch/pipensx/pipensx.nro",
                               "--restore-archive", "0100000000010000"};
    assert(!pipensx::parseEshopModeFlag(3, argvOther));
    const char* argvEshop[] = {"sdmc:/switch/pipensx/pipensx.nro",
                               "--eshop-mode"};
    assert(pipensx::parseEshopModeFlag(2, argvEshop));
}

void testInstallUpdateMigrateUninstall() {
    const fs::path root =
        fs::temp_directory_path() / "pipensx_test_eshop_override";
    fs::remove_all(root);
    const fs::path sd = root / "sd";
    const fs::path romfs = root / "romfs";
    writeFile(romfs / "eshop-override/exefs-1042.nsp", "PFS0-1042-v1");
    writeFile(romfs / "eshop-override/exefs-100b.nsp", "PFS0-100B-v1");

    // 1. Fresh install on FW 21 -> installs under 010000000000100B.
    {
        pipensx::EshopOverrideService svc(sd.string(), romfs.string(), 21);
        auto st = svc.inspect();
        assert(st.bundledAvailable);
        assert(!st.installed);
        assert(!st.updateAvailable);
        assert(st.targetTitleId == "010000000000100B");

        std::string err;
        assert(svc.install(err));
        assert(err.empty());

        st = svc.inspect();
        assert(st.fullyInstalled());
        assert(!st.updateAvailable);
        assert(!st.installedOnStaleTitleId);
        assert(readFile(sd / "atmosphere/contents/010000000000100B/exefs.nsp") ==
               "PFS0-1042-v1" ? false : true);
        assert(readFile(sd / "atmosphere/contents/010000000000100B/exefs.nsp") ==
               "PFS0-100B-v1");
        assert(pipensx::eshopConfigHasEscapeKey(
            readFile(sd / "atmosphere/contents/010000000000100B/config.ini")));
    }

    // 2. Simulate console upgrade FW 21 -> FW 22: flags stale Title ID and
    // updateAvailable; reinstall migrates to 1042 and removes 100B.
    {
        pipensx::EshopOverrideService svc(sd.string(), romfs.string(), 22);
        auto st = svc.inspect();
        assert(st.targetTitleId == "0100000000001042");
        assert(!st.installed);
        assert(st.installedOnStaleTitleId);
        assert(st.updateAvailable);

        std::string err;
        assert(svc.install(err));
        st = svc.inspect();
        assert(st.fullyInstalled());
        assert(!st.installedOnStaleTitleId);
        assert(!st.updateAvailable);
        assert(!fs::exists(
            sd / "atmosphere/contents/010000000000100B/exefs.nsp"));
        assert(readFile(sd / "atmosphere/contents/0100000000001042/exefs.nsp") ==
               "PFS0-1042-v1");
    }

    // 3. Bundled binary updated -> detects updateAvailable and replaces cleanly.
    writeFile(romfs / "eshop-override/exefs-1042.nsp", "PFS0-1042-v2");
    {
        pipensx::EshopOverrideService svc(sd.string(), romfs.string(), 22);
        auto st = svc.inspect();
        assert(st.installed);
        assert(st.updateAvailable);

        std::string err;
        assert(svc.install(err));
        st = svc.inspect();
        assert(st.fullyInstalled());
        assert(!st.updateAvailable);
        assert(readFile(sd / "atmosphere/contents/0100000000001042/exefs.nsp") ==
               "PFS0-1042-v2");
    }

    // 4. Uninstall cleans both 1042 and 100B.
    writeFile(sd / "atmosphere/contents/010000000000100B/exefs.nsp", "stale");
    {
        pipensx::EshopOverrideService svc(sd.string(), romfs.string(), 22);
        std::string err;
        assert(svc.uninstall(err));
        auto st = svc.inspect();
        assert(!st.installed);
        assert(!st.installedOnStaleTitleId);
        assert(!fs::exists(
            sd / "atmosphere/contents/0100000000001042/exefs.nsp"));
        assert(!fs::exists(
            sd / "atmosphere/contents/010000000000100B/exefs.nsp"));
    }

    fs::remove_all(root);
}

} // namespace

int main() {
    testPureHelpers();
    testInstallUpdateMigrateUninstall();
    std::cout << "test_eshop_override: all tests passed\n";
    return 0;
}
