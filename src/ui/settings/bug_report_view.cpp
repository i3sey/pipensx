#include "ui/settings/bug_report_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "app/bug_report.hpp"
#include "qrcodegen/qrcodegen.hpp"
#include "ui/common/ui_helpers.hpp"
#include "ui/i18n.hpp"
#include "ui/theme.hpp"

extern "C" {
#include "core/util.h"
}

namespace pipensx::ui {

namespace {

// Quiet zone the QR spec asks for around a code, in modules. It is part of the
// card: the paper the code is drawn on extends this far past the last module.
constexpr int kQuietZone = 4;

// Smallest QR ever produced (version 1).
constexpr int kMinModules = 21;

// Gap between neighbouring cards, in pixels.
constexpr float kCardGap = 12.0f;

// Most codes we are willing to put on one screen. Past this the reporter has
// to aim a camera at postage stamps, and every extra code is another chance
// for one to come out unreadable and void the whole report.
constexpr std::size_t kMaxCodes = 6;

qrcodegen::QrCode::Ecc toQrEcc(QrEcc ecc) {
    return ecc == QrEcc::Quartile ? qrcodegen::QrCode::Ecc::QUARTILE
                                  : qrcodegen::QrCode::Ecc::MEDIUM;
}

// Modules a chunk of `bytes` needs at this correction level, or 0 if it does
// not encode at all.
int modulesFor(std::size_t bytes, qrcodegen::QrCode::Ecc ecc) {
    try {
        const std::vector<std::uint8_t> probe(bytes, 0xA5);
        return qrcodegen::QrCode::encodeBinary(probe, ecc).getSize();
    } catch (const std::exception&) {
        return 0;
    }
}

// Largest payload that still fits within `maxModules`, header included, as
// bytes of the compressed stream. Found by trial encodes rather than a
// capacity table: qrcodegen already knows the answer exactly, and a table
// copied out of the spec is one more thing that can silently drift.
std::size_t payloadForModules(int maxModules, qrcodegen::QrCode::Ecc ecc) {
    static std::mutex cacheMutex;
    static std::map<std::pair<int, int>, std::size_t> cache;
    const auto key = std::make_pair(maxModules, static_cast<int>(ecc));
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        if (auto found = cache.find(key); found != cache.end())
            return found->second;
    }

    std::size_t lo = 0;                     // known to fit
    std::size_t hi = kBugReportMaxTailBytes; // known not to
    if (modulesFor(kBugReportHeaderSize + 1, ecc) > maxModules) {
        std::lock_guard<std::mutex> lock(cacheMutex);
        cache[key] = 0;
        return 0;
    }
    while (hi - lo > 1) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const int modules = modulesFor(kBugReportHeaderSize + mid, ecc);
        if (modules > 0 && modules <= maxModules)
            lo = mid;
        else
            hi = mid;
    }
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        cache[key] = lo;
    }
    return lo;
}

// How the codes are laid out on the free rectangle, and how much log that
// buys. Derived from the box the grid actually got, never hardcoded: the
// screen is what decides how big a module can be, and the module size is what
// decides how much fits.
struct GridPlan {
    std::size_t count = 1;
    std::size_t cols = 1;
    float cell = 0.0f;             // side of one card, pixels
    std::size_t payloadBytes = 0;  // compressed bytes per card
};

// The best arrangement of `count` codes on this box, or nothing if even one
// module row does not fit. Every column split is tried, not just the square
// one: the free area is wide and short (about 1216x400 on a 720p screen), so
// three codes side by side keep a 397px cell while a 2x2 grid drops to 194px -
// four times less log for the same screen.
std::optional<GridPlan> planGrid(std::size_t count, float width, float height,
                                 float minPixels, qrcodegen::QrCode::Ecc ecc) {
    std::optional<GridPlan> best;
    for (std::size_t cols = 1; cols <= count; ++cols) {
        const std::size_t rows = (count + cols - 1) / cols;
        const float cellW =
            (width - kCardGap * static_cast<float>(cols - 1)) /
            static_cast<float>(cols);
        const float cellH =
            (height - kCardGap * static_cast<float>(rows - 1)) /
            static_cast<float>(rows);
        const float cell = std::floor(std::min(cellW, cellH));
        const int maxModules =
            static_cast<int>(std::floor(cell / minPixels)) - kQuietZone * 2;
        if (maxModules < kMinModules)
            continue;
        const std::size_t payload = payloadForModules(maxModules, ecc);
        if (payload == 0)
            continue;
        if (!best || payload > best->payloadBytes)
            best = GridPlan{count, cols, cell, payload};
    }
    return best;
}

// Every arrangement worth trying for this box, fewest codes first.
std::vector<GridPlan> planGrids(float width, float height, float minPixels,
                                qrcodegen::QrCode::Ecc ecc) {
    std::vector<GridPlan> plans;
    for (std::size_t count = 1; count <= kMaxCodes; ++count) {
        if (auto plan = planGrid(count, width, height, minPixels, ecc))
            plans.push_back(*plan);
    }
    return plans;
}

// One bug-report chunk drawn as a QR code. Unlike the About page's QrCodeView
// this hardcodes the theme-independent black-on-white "paper"/"ink" tokens
// (theme::qrPaper/qrInk) so a camera photo of a TV - even in dark mode - has
// maximum scan contrast. Encodes raw bytes (encodeBinary), not text.
//
// The card sizes itself to a whole number of module pixels within the cell it
// is given, so the code is as large as the cell allows and the leftover is
// zero instead of a white border of arbitrary width.
//
// The code goes to the GPU as one texture of one texel per module, drawn as a
// single nearest-filtered quad. Drawing a rect per module instead is what the
// About page does and it is fine there for one small code, but deko3d issues a
// draw command per subpath: a screenful of full-size codes is thousands of
// them, which exhausts the frame's command memory and aborts the process
// inside nvgEndFrame.
class ReportQrView : public brls::View {
  public:
    ReportQrView(std::optional<qrcodegen::QrCode> qr, float cell)
        : qr_(std::move(qr)) {
        cells_ = (qr_ ? qr_->getSize() : kMinModules) + kQuietZone * 2;
        const float pixelsPerModule =
            std::max(1.0f, std::floor(cell / static_cast<float>(cells_)));
        drawnSize_ = pixelsPerModule * static_cast<float>(cells_);
        setWidth(cell);
        setHeight(cell);
        // Upload here rather than lazily in draw(): deko3d uploads a texture by
        // submitting to the render queue and waiting on it, which must not
        // happen while the frame's commands are being recorded. Views are only
        // built outside a frame (see GridBox::onLayout and the Y action).
        texture_ = createTexture(brls::Application::getNVGContext());
    }

    ~ReportQrView() override {
        if (texture_ > 0)
            nvgDeleteImage(brls::Application::getNVGContext(), texture_);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style, brls::FrameContext*) override {
        nvgBeginPath(vg);
        nvgRect(vg, x, y, width, height);
        nvgFillColor(vg, theme::qrPaper());
        nvgFill(vg);
        if (texture_ <= 0)
            return;
        const float size = std::min({drawnSize_, width, height});
        const float originX = std::round(x + (width - size) * 0.5f);
        const float originY = std::round(y + (height - size) * 0.5f);
        const NVGpaint paint =
            nvgImagePattern(vg, originX, originY, size, size, 0.0f, texture_, 1.0f);
        nvgBeginPath(vg);
        nvgRect(vg, originX, originY, size, size);
        nvgFillPaint(vg, paint);
        nvgFill(vg);
    }

  private:
    // One texel per module, quiet zone included, so the quad scales by a whole
    // number and every module lands on the same count of screen pixels.
    int createTexture(NVGcontext* vg) {
        const NVGcolor paper = theme::qrPaper();
        const NVGcolor ink = theme::qrInk();
        std::vector<std::uint8_t> pixels(
            static_cast<std::size_t>(cells_) * cells_ * 4);
        for (int row = 0; row < cells_; row++) {
            for (int col = 0; col < cells_; col++) {
                const bool dark =
                    qr_ && qr_->getModule(col - kQuietZone, row - kQuietZone);
                const NVGcolor& color = dark ? ink : paper;
                std::uint8_t* texel =
                    &pixels[(static_cast<std::size_t>(row) * cells_ + col) * 4];
                for (int channel = 0; channel < 4; channel++)
                    texel[channel] = static_cast<std::uint8_t>(
                        std::clamp(color.rgba[channel], 0.0f, 1.0f) * 255.0f);
            }
        }
        return nvgCreateImageRGBA(vg, cells_, cells_, NVG_IMAGE_NEAREST,
                                  pixels.data());
    }

    std::optional<qrcodegen::QrCode> qr_;
    int cells_ = kMinModules + kQuietZone * 2;
    float drawnSize_ = 0.0f;
    int texture_ = 0;
};

// Re-paint footer hints once the push transition unblocks input so they don't
// stay stuck in brls/text_disabled after GridBox::onLayout gives focus early.
class ReportFrame : public brls::AppletFrame {
  public:
    explicit ReportFrame(brls::View* content) : brls::AppletFrame(content) {}

    void onShowAnimationEnd() override {
        brls::AppletFrame::onShowAnimationEnd();
        brls::sync([] {
            brls::Application::getGlobalHintsUpdateEvent()->fire();
        });
    }
};

// Box that reports its own size once borealis has laid it out. The grid can
// only be built against the rectangle it really got, and that is not known
// until then.
class GridBox : public brls::Box {
  public:
    GridBox() : brls::Box(brls::Axis::COLUMN) {}

    void setResizeHandler(std::function<void(float, float)> handler) {
        handler_ = std::move(handler);
    }

    void onLayout() override {
        brls::Box::onLayout();
        const float width = getWidth();
        const float height = getHeight();
        if (!handler_ || width <= 0.0f || height <= 0.0f)
            return;
        // Rebuilding children re-enters layout; only react to a box that
        // actually changed size, or this never settles.
        if (std::abs(width - laidOutWidth_) < 1.0f &&
            std::abs(height - laidOutHeight_) < 1.0f)
            return;
        laidOutWidth_ = width;
        laidOutHeight_ = height;
        // onLayout arrives from inside yoga's own tree walk, where adding or
        // removing children corrupts the walk. Hand the work to the next main
        // loop tick instead.
        brls::sync([handler = handler_, width, height] {
            handler(width, height);
        });
    }

  private:
    std::function<void(float, float)> handler_;
    float laidOutWidth_ = 0.0f;
    float laidOutHeight_ = 0.0f;
};

std::uint16_t makeSessionId() {
#ifdef __SWITCH__
    std::uint8_t bytes[2];
    rand_bytes(bytes, sizeof(bytes));
    return static_cast<std::uint16_t>((bytes[0] << 8) | bytes[1]);
#else
    // Deterministic on PC so this screen renders stably in tests.
    return 0x5A5A;
#endif
}

brls::Label* centeredLabel(float fontSize, NVGcolor color) {
    auto* label = new brls::Label();
    label->setFontSize(fontSize);
    label->setTextColor(color);
    label->setHorizontalAlign(brls::HorizontalAlign::CENTER);
    label->setWidthPercentage(100);
    return label;
}

}  // namespace

BugReportActivity::BugReportActivity(DownloadManager* manager,
                                     CatalogService* catalog,
                                     GameMetadataService* metadata,
                                     InstalledTitleService* installed,
                                     std::optional<BugReportFixture> fixture,
                                     bool startDetailed)
    : manager_(manager), catalog_(catalog), metadata_(metadata),
      installed_(installed), fixture_(std::move(fixture)),
      detailed_(startDetailed) {
    auto* root = new brls::Box(brls::Axis::COLUMN);
    root->setPadding(16, 24, 16, 24);
    root->setAlignItems(brls::AlignItems::CENTER);

    auto* notice = centeredLabel(theme::kFontCaption, theme::textTertiary());
    notice->setText(tr("pipensx/settings/report_notice"));
    root->addView(notice);

    summary_ = centeredLabel(theme::kFontSmall, theme::textSecondary());
    summary_->setMarginTop(6);
    root->addView(summary_);

    auto* grid = new GridBox();
    grid->setGrow(1);
    grid->setWidthPercentage(100);
    grid->setMarginTop(10);
    grid->setAlignItems(brls::AlignItems::CENTER);
    grid->setJustifyContent(brls::JustifyContent::CENTER);
    // The only focusable view on the screen. Without one, focus stays on the
    // settings row that opened this activity: its highlight hangs over the
    // report, its hints fill the bottom bar, and Y never reaches us. The
    // highlight is hidden because there is nothing here to point at.
    grid->setFocusable(true);
    grid->setHideHighlight(true);
    auto alive = alive_;
    grid->setResizeHandler([this, alive](float width, float height) {
        // The handler runs a tick late (see GridBox::onLayout), by which time
        // the reporter may already have pressed B.
        if (!alive->load())
            return;
        gridWidth_ = width;
        gridHeight_ = height;
        renderReport();
    });
    gridHost_ = grid;
    root->addView(grid);

    caption_ = centeredLabel(theme::kFontBody, theme::textPrimary());
    caption_->setMarginTop(10);
    root->addView(caption_);

    hint_ = centeredLabel(theme::kFontCaption, theme::textTertiary());
    hint_->setMarginTop(4);
    root->addView(hint_);

    frame_ = new ReportFrame(root);
    frame_->setTitle(tr("pipensx/settings/report_bug"));
}

std::string BugReportActivity::renderedState() {
    std::size_t codes = 0;
    if (gridHost_) {
        for (brls::View* row : gridHost_->getChildren())
            codes += static_cast<brls::Box*>(row)->getChildren().size();
    }
    return std::string(detailed_ ? "detailed " : "photo ") +
           std::to_string(codes) + " " +
           (caption_ ? caption_->getFullText() : std::string());
}

BugReportActivity::~BugReportActivity() {
    alive_->store(false);
}

brls::View* BugReportActivity::createContentView() {
    return frame_;
}

void BugReportActivity::onContentAvailable() {
    registerAction(
        tr("pipensx/settings/report_more_detail"), brls::BUTTON_Y,
        [this](brls::View*) {
            detailed_ = !detailed_;
            renderReport();
            return true;
        },
        false);

    captureReport();
    renderReport();
    brls::Application::giveFocus(gridHost_);
}

struct BugReportActivity::RenderedReport {
    bool valid = false;
    GridPlan chosen;
    BugReport report;
    std::vector<std::optional<qrcodegen::QrCode>> codes;
};

BugReportActivity::RenderedReport BugReportActivity::buildRenderedReport(
    const std::string& tail, std::uint16_t sessionId, float width,
    float height, bool detailed) {
    RenderedReport out;
    // Photographing a TV needs fat modules; a Capture-button screenshot is
    // pixel-exact, so it can afford thin ones and carry far more log.
    const qrcodegen::QrCode::Ecc ecc = detailed
                                           ? qrcodegen::QrCode::Ecc::MEDIUM
                                           : qrcodegen::QrCode::Ecc::QUARTILE;
    const float minPixels = detailed ? 2.0f : 4.0f;

    // Pick the arrangement that loses the least log, and among equals the one
    // with the fewest codes: every extra code is one more the reporter has to
    // get in focus. Losing nothing beats dropping telemetry, which beats
    // cutting history.
    const std::vector<GridPlan> plans =
        planGrids(width, height, minPixels, ecc);
    int bestFidelity = -1;
    std::size_t bestCapacity = 0;
    for (const GridPlan& plan : plans) {
        const BugReportConfig config{plan.count, plan.payloadBytes,
                                     detailed ? QrEcc::Medium
                                              : QrEcc::Quartile,
                                     detailed};
        BugReport candidate = buildBugReport(tail, config, sessionId);
        const int fidelity =
            (candidate.truncated ? 0 : 2) + (candidate.filtered ? 0 : 1);
        const std::size_t capacity = plan.count * plan.payloadBytes;
        // Truncated candidates are ranked by how much they carried, so a
        // hopeless tail still gets the largest grid rather than the first one.
        const bool better =
            fidelity > bestFidelity ||
            (fidelity == bestFidelity && candidate.truncated &&
             capacity > bestCapacity);
        if (!better)
            continue;
        out.report = std::move(candidate);
        out.chosen = plan;
        bestFidelity = fidelity;
        bestCapacity = capacity;
        if (bestFidelity == 3)
            break;
    }
    if (bestFidelity < 0)
        return out;
    out.valid = true;
    out.codes.reserve(out.report.chunks.size());
    for (const auto& chunk : out.report.chunks) {
        try {
            out.codes.emplace_back(
                qrcodegen::QrCode::encodeBinary(chunk, ecc));
        } catch (const std::exception&) {
            out.codes.emplace_back(std::nullopt);
        }
    }
    return out;
}

// Snapshot the device and read the log once, on entry. Re-reading per redraw
// would append another snapshot line every time and shuffle the report id
// under the reporter mid-photo.
void BugReportActivity::captureReport() {
    if (fixture_) {
        tail_ = fixture_->log;
        sessionId_ = makeSessionId();
        captured_ = true;
        applySummary(fixture_->snapshot);
        return;
    }

    SystemSnapshot snapshot{};
    if (manager_) {
        for (const DownloadTask& task : manager_->snapshotUi()) {
            if (task.status == DownloadStatus::Error)
                ++snapshot.errors;
            else if (task.status != DownloadStatus::Completed &&
                     task.status != DownloadStatus::Installed &&
                     task.status != DownloadStatus::Paused)
                ++snapshot.active;
        }
    }
    snapshot.hos = hosversionGet();
    snapshot.operationMode = static_cast<int>(appletGetOperationMode());
    snapshot.telemetry = telemetry_enabled() != 0;
    snapshot.catalog = catalog_ ? catalog_->entries().size() : 0;
    snapshot.metadata = metadata_ ? metadata_->size() : 0;
    snapshot.installed = installed_ ? installed_->titles().size() : 0;

    summary_->setText(tr("pipensx/settings/checking"));
    caption_->setText(tr("pipensx/settings/checking"));
    auto alive = alive_;
    brls::async([this, alive, snapshot]() mutable {
        struct statvfs storage {};
        if (statvfs("sdmc:/", &storage) == 0)
            snapshot.freeBytes = static_cast<uint64_t>(storage.f_bavail) *
                                 static_cast<uint64_t>(storage.f_frsize);
        diagnostic_snapshot(
            "system", "report",
            "version=%s hos=%u.%u.%u operation_mode=%d telemetry=%d "
            "catalog=%zu metadata=%zu installed=%zu active=%zu errors=%zu "
            "sd_free_bytes=%llu",
            PIPENSX_VERSION, HOSVER_MAJOR(snapshot.hos),
            HOSVER_MINOR(snapshot.hos), HOSVER_MICRO(snapshot.hos),
            snapshot.operationMode, snapshot.telemetry ? 1 : 0,
            snapshot.catalog, snapshot.metadata, snapshot.installed,
            snapshot.active, snapshot.errors,
            static_cast<unsigned long long>(snapshot.freeBytes));
        std::string tail = readApplicationLogTail(kBugReportMaxTailBytes);
        const std::uint16_t sid = makeSessionId();
        brls::sync([this, alive, snapshot, tail = std::move(tail), sid]() mutable {
            if (!alive->load())
                return;
            tail_ = std::move(tail);
            sessionId_ = sid;
            captured_ = true;
            applySummary(snapshot);
            renderReport();
        });
    });
}

void BugReportActivity::applySummary(const SystemSnapshot& snapshot) {
    char freeBytes[16];
    fmt_bytes(freeBytes, sizeof(freeBytes), snapshot.freeBytes);
    summary_->setText(
        tr("pipensx/settings/report_summary", PIPENSX_VERSION,
           std::to_string(HOSVER_MAJOR(snapshot.hos)) + "." +
               std::to_string(HOSVER_MINOR(snapshot.hos)) + "." +
               std::to_string(HOSVER_MICRO(snapshot.hos)),
           freeBytes, static_cast<int>(snapshot.installed),
           static_cast<int>(snapshot.catalog),
           static_cast<int>(snapshot.active),
           static_cast<int>(snapshot.errors)));
}

void BugReportActivity::renderReport() {
    if (!gridHost_ || !captured_ || gridWidth_ <= 0.0f || gridHeight_ <= 0.0f)
        return;

    if (fixture_) {
        RenderedReport rendered = buildRenderedReport(
            tail_, sessionId_, gridWidth_, gridHeight_, detailed_);
        applyRenderedReport(rendered);
        return;
    }

    const std::uint64_t gen = ++renderGen_;
    caption_->setText(tr("pipensx/settings/checking"));
    auto alive = alive_;
    const std::string tail = tail_;
    const std::uint16_t sessionId = sessionId_;
    const float width = gridWidth_;
    const float height = gridHeight_;
    const bool detailed = detailed_;
    brls::async([this, alive, gen, tail, sessionId, width, height, detailed] {
        RenderedReport rendered =
            buildRenderedReport(tail, sessionId, width, height, detailed);
        brls::sync([this, alive, gen, rendered = std::move(rendered)]() mutable {
            if (!alive->load() || gen != renderGen_)
                return;
            applyRenderedReport(rendered);
        });
    });
}

void BugReportActivity::applyRenderedReport(const RenderedReport& rendered) {
    if (!rendered.valid)
        return;

    gridHost_->clearViews();
    const std::size_t count = rendered.codes.size();
    for (std::size_t i = 0; i < count;) {
        auto* row = new brls::Box(brls::Axis::ROW);
        row->setJustifyContent(brls::JustifyContent::CENTER);
        row->setAlignItems(brls::AlignItems::CENTER);
        for (std::size_t c = 0; c < rendered.chosen.cols && i < count;
             ++c, ++i) {
            auto* qr = new ReportQrView(rendered.codes[i],
                                        rendered.chosen.cell);
            qr->setMargins(kCardGap * 0.5f, kCardGap * 0.5f, kCardGap * 0.5f,
                           kCardGap * 0.5f);
            row->addView(qr);
        }
        gridHost_->addView(row);
    }
    // clearViews() destroyed whatever held focus inside the grid, and the
    // grid itself is what should hold it anyway.
    brls::Application::giveFocus(gridHost_);

    char id[8];
    std::snprintf(id, sizeof(id), "%04X", sessionId_);
    std::string caption;
    if (tail_.empty())
        caption = tr("pipensx/settings/report_empty");
    else if (rendered.report.truncated)
        caption = tr("pipensx/settings/report_id_truncated", id,
                     static_cast<int>(count));
    else if (rendered.report.filtered)
        caption = tr("pipensx/settings/report_id_filtered", id,
                     static_cast<int>(count));
    else
        caption = tr("pipensx/settings/report_id", id, static_cast<int>(count));
    caption_->setText(caption);

    hint_->setText(detailed_ ? tr("pipensx/settings/report_hint_detailed")
                             : tr("pipensx/settings/report_hint"));
}

}  // namespace pipensx::ui
