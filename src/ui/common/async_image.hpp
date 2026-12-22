#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <borealis.hpp>
#include <yoga/Yoga.h>

#include "app/game_metadata_service.hpp"
#include "app/stream_install_flag.hpp"
#include "ui/common/image_upload_budget.hpp"

extern "C" {
#include "core/util.h"
}

namespace pipensx::ui {

// Full-res covers (~360px RGBA) are what blew Horizon's ~4 MB mapping
// slack during stream-install. A 160px nearest preview is ~102 KB; ~20
// tiles still fit the headroom and stay readable until the worker exits.
constexpr int kStreamInstallPreviewDim = 160;

inline void nearestDownscaleRgba(const uint8_t* src, int sw, int sh,
                                 std::vector<uint8_t>& dst, int& dw, int& dh,
                                 int maxDim) {
    const int longEdge = std::max(sw, sh);
    if (longEdge <= maxDim) {
        dw = sw;
        dh = sh;
        dst.assign(src, src + static_cast<size_t>(sw) * sh * 4);
        return;
    }
    dw = std::max(1, sw * maxDim / longEdge);
    dh = std::max(1, sh * maxDim / longEdge);
    dst.resize(static_cast<size_t>(dw) * dh * 4);
    for (int y = 0; y < dh; ++y) {
        const int sy = y * sh / dh;
        for (int x = 0; x < dw; ++x) {
            const int sx = x * sw / dw;
            std::memcpy(dst.data() + (static_cast<size_t>(y) * dw + x) * 4,
                        src + (static_cast<size_t>(sy) * sw + sx) * 4, 4);
        }
    }
}

struct ImageRequestState {
    std::atomic<uint64_t> generation {0};
    std::atomic<bool> pending {false};
};

class AsyncRgbaImage;

struct AsyncImageLifetime {
    std::mutex mutex;
    AsyncRgbaImage* image = nullptr;
};

inline uint64_t& imageUploadFrameNumber() {
    static uint64_t frameNumber = 0;
    return frameNumber;
}

inline ImageUploadBudget& imageUploadBudget() {
    static ImageUploadBudget budget;
    return budget;
}

// Called exactly once immediately before Borealis renders a real frame.
inline void beginImageUploadFrame() {
    ++imageUploadFrameNumber();
}

class AsyncRgbaImage : public brls::Image {
public:
    using RequestCurrent = std::function<bool()>;

    AsyncRgbaImage() : lifetime_(std::make_shared<AsyncImageLifetime>()) {
        lifetime_->image = this;
    }

    ~AsyncRgbaImage() override {
        std::lock_guard<std::mutex> lock(lifetime_->mutex);
        lifetime_->image = nullptr;
    }

    void setPosterBackdrop(bool enabled) { posterBackdrop_ = enabled; }
    void setDrawScale(float scale) { drawScale_ = scale; }

    void innerSetImage(int tex) override {
        if (hasFixedYogaDimensions()) {
            if (tex == 0) {
                brls::Logger::error("Cannot set texture: 0");
                return;
            }
            NVGcontext* vg = brls::Application::getNVGContext();
            if (this->texture != 0 && this->freeTexture)
                nvgDeleteImage(vg, this->texture);
            this->texture = tex;
            int w = 0;
            int h = 0;
            nvgImageSize(vg, this->texture, &w, &h);
            this->originalImageWidth = static_cast<float>(w);
            this->originalImageHeight = static_cast<float>(h);
            if (this->getWidth() > 0.0f && this->getHeight() > 0.0f)
                this->invalidateImageBounds();
            return;
        }
        brls::Image::innerSetImage(tex);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height,
              brls::Style style, brls::FrameContext* ctx) override {
        scheduleDeferredUpload();
        if (this->texture == 0)
            return;
        if (artworkFadeStartedUs_ != 0) {
            const float t = std::min(1.0f,
                static_cast<float>(now_us() - artworkFadeStartedUs_) / 180000.0f);
            // A quiet reveal over the existing placeholder; layout stays fixed.
            setAlpha(std::max(0.001f, t * (2.0f - t)));
            if (t >= 1.0f)
                artworkFadeStartedUs_ = 0;
        }
        const bool scaled = drawScale_ != 1.0f;
        if (scaled) {
            nvgSave(vg);
            const float cx = x + width * 0.5f;
            const float cy = y + height * 0.5f;
            nvgTranslate(vg, cx, cy);
            nvgScale(vg, drawScale_, drawScale_);
            nvgTranslate(vg, -cx, -cy);
        }
        if (this->scalingType == brls::ImageScalingType::FIT) {
            // Reuse the same texture for a dim full-bleed background behind
            // square icons. Keep the foreground intact without a blur pass.
            if (posterBackdrop_ && imageHeight > 0 && imageHeight < height * 0.9f) {
                const float fillWidth = imageWidth * height / imageHeight;
                const auto backdrop = nvgImagePattern(vg, x + (width - fillWidth) / 2,
                    y, fillWidth, height, 0, texture, 0.26f);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, x, y, width, height, getCornerRadius());
                nvgFillPaint(vg, a(backdrop));
                nvgFill(vg);
            }
            float coordX = x + this->imageX;
            float coordY = y + this->imageY;
            this->paint.xform[4] = coordX;
            this->paint.xform[5] = coordY;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, coordX, coordY, this->imageWidth,
                           this->imageHeight, getCornerRadius());
            nvgFillPaint(vg, a(this->paint));
            nvgFill(vg);
        } else {
            brls::Image::draw(vg, x, y, width, height, style, ctx);
        }
        if (scaled)
            nvgRestore(vg);
    }

    void resetArtwork() {
        deferred_.reset();
        uploadScheduled_ = false;
        artworkFadeStartedUs_ = 0;
        setAlpha(1.0f);
        clear();
    }

    bool hasArtwork() {
        return getTexture() != 0 || deferred_.has_value();
    }

    // UI_PLAN F6: synchronous upload for memory-cache hits. UI thread only
    // (needs the live NVG context) — the cover paints in the same frame,
    // so catalog re-entry shows no placeholder flash.
    void setRgbaNow(std::shared_ptr<const std::vector<uint8_t>> pixels,
                    int width, int height, RequestCurrent current = {}) {
        if (!pixels || pixels->empty() || width <= 0 || height <= 0)
            return;
        deferred_ = DeferredRgba{std::move(pixels), width, height,
                                 std::move(current)};
        // A recycled cell must not paint the previous item's texture while it
        // waits for its turn in the frame budget.
        clear();
    }

    void setRgbaNow(const uint8_t* pixels, int width, int height,
                    RequestCurrent current = {}) {
        if (!pixels || width <= 0 || height <= 0)
            return;
        const size_t bytes =
            static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        setRgbaNow(std::make_shared<std::vector<uint8_t>>(
                       pixels, pixels + bytes),
                   width, height, std::move(current));
    }

    void setRgbaAsync(std::function<void(std::function<void(
        std::shared_ptr<const std::vector<uint8_t>>, int, int)>)> provider,
        RequestCurrent current = {}) {
        std::weak_ptr<AsyncImageLifetime> weakLifetime = lifetime_;
        provider([weakLifetime, current = std::move(current)](
            std::shared_ptr<const std::vector<uint8_t>> pixels,
            int width, int height) {
            brls::sync([weakLifetime, pixels = std::move(pixels),
                        width, height, current] {
                auto lifetime = weakLifetime.lock();
                if (!lifetime)
                    return;
                std::lock_guard<std::mutex> lock(lifetime->mutex);
                if (!lifetime->image || (current && !current()))
                    return;
                lifetime->image->applyRgba(std::move(pixels), width, height,
                                           current);
            });
        });
    }

private:
    struct DeferredRgba {
        DeferredRgba(std::shared_ptr<const std::vector<uint8_t>> value,
                     int imageWidth, int imageHeight,
                     RequestCurrent requestCurrent)
            : pixels(std::move(value)), width(imageWidth),
              height(imageHeight), current(std::move(requestCurrent)) {}

        std::shared_ptr<const std::vector<uint8_t>> pixels;
        int width = 0;
        int height = 0;
        RequestCurrent current;
        std::vector<uint8_t> preview;
        int previewWidth = 0;
        int previewHeight = 0;
    };

    bool hasFixedYogaDimensions() {
        YGNodeRef node = getYGNode();
        if (!node)
            return false;
        const YGUnit wUnit = YGNodeStyleGetWidth(node).unit;
        const YGUnit hUnit = YGNodeStyleGetHeight(node).unit;
        return (wUnit == YGUnitPoint || wUnit == YGUnitPercent) &&
               (hUnit == YGUnitPoint || hUnit == YGUnitPercent);
    }

    bool uploadRgba(const uint8_t* pixels, int width, int height,
                    bool deferred, const RequestCurrent& current) {
        const size_t bytes =
            static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        const uint64_t frameNumber = imageUploadFrameNumber();
        ImageUploadBudget& budget = imageUploadBudget();
        if (!budget.canUpload(frameNumber, bytes))
            return false;
        // Generation may have changed while this upload waited for a visible
        // draw and for earlier textures to consume their frame budget.
        if (current && !current())
            return false;
        const uint64_t startedUs = now_us();
        NVGcontext* vg = brls::Application::getNVGContext();
        const bool firstArtwork = this->texture == 0;
        const bool fixedDims = hasFixedYogaDimensions();
        innerSetImage(nvgCreateImageRGBA(vg, width, height, 0, pixels));
        if (firstArtwork && this->texture != 0) {
            artworkFadeStartedUs_ = now_us();
            setAlpha(0.001f);
        }
        if (!fixedDims)
            invalidateImageBounds();
        const uint64_t durationUs = now_us() - startedUs;
        budget.recordUpload(frameNumber, bytes, durationUs);
        if (telemetry_enabled())
            telemetry_log(
                "ui", "image",
                "event=upload duration_us=%llu bytes=%llu deferred=%d",
                (unsigned long long)durationUs,
                (unsigned long long)bytes,
                deferred ? 1 : 0);
        return true;
    }

    void applyRgba(std::shared_ptr<const std::vector<uint8_t>> pixels,
                   int width, int height, RequestCurrent current) {
        if (!pixels || pixels->empty() || width <= 0 || height <= 0)
            return;
        deferred_ = DeferredRgba{std::move(pixels), width, height,
                                 std::move(current)};
    }

    void scheduleDeferredUpload() {
        if (!deferred_ || uploadScheduled_)
            return;
        if (deferred_->current && !deferred_->current()) {
            deferred_.reset();
            return;
        }
        uploadScheduled_ = true;
        std::weak_ptr<AsyncImageLifetime> weakLifetime = lifetime_;
        // Upload textures via brls::sync() before the next nvgBeginFrame() so
        // deko3d's transferQueue.waitIdle() never stalls mid-frame draw().
        brls::sync([weakLifetime] {
            auto lifetime = weakLifetime.lock();
            if (!lifetime)
                return;
            std::lock_guard<std::mutex> lock(lifetime->mutex);
            if (!lifetime->image)
                return;
            lifetime->image->uploadScheduled_ = false;
            lifetime->image->flushDeferred();
        });
    }

    void flushDeferred() {
        if (!deferred_)
            return;
        if (deferred_->current && !deferred_->current()) {
            deferred_.reset();
            return;
        }

        if (streamInstallActive()) {
            if (deferred_->pixels &&
                std::max(deferred_->width, deferred_->height) <=
                    kStreamInstallPreviewDim) {
                if (uploadRgba(deferred_->pixels->data(), deferred_->width,
                               deferred_->height, true, deferred_->current))
                    deferred_.reset();
                return;
            }
            if (deferred_->preview.empty() && deferred_->pixels) {
                nearestDownscaleRgba(
                    deferred_->pixels->data(), deferred_->width,
                    deferred_->height, deferred_->preview,
                    deferred_->previewWidth, deferred_->previewHeight,
                    kStreamInstallPreviewDim);
                // Drop the full-res buffer immediately so active stream-installs
                // never pin megabytes of decoded RGBA on the UI heap.
                deferred_->pixels.reset();
            }
            if (!deferred_->preview.empty() &&
                uploadRgba(deferred_->preview.data(),
                           deferred_->previewWidth,
                           deferred_->previewHeight, true,
                           deferred_->current)) {
                deferred_.reset();
            }
            return;
        }

        if (deferred_->pixels) {
            if (uploadRgba(deferred_->pixels->data(), deferred_->width,
                           deferred_->height, true, deferred_->current))
                deferred_.reset();
        } else if (!deferred_->preview.empty()) {
            if (uploadRgba(deferred_->preview.data(),
                           deferred_->previewWidth,
                           deferred_->previewHeight, true,
                           deferred_->current))
                deferred_.reset();
        } else {
            deferred_.reset();
        }
    }

    uint64_t artworkFadeStartedUs_ = 0;
    bool posterBackdrop_ = false;
    float drawScale_ = 1.0f;
    bool uploadScheduled_ = false;
    std::shared_ptr<AsyncImageLifetime> lifetime_;
    std::optional<DeferredRgba> deferred_;
};

inline void loadImageInto(AsyncRgbaImage* image, GameMetadataService* service,
                   const std::string& url,
                   const std::shared_ptr<ImageRequestState>& state,
                   uint64_t generation,
                   int maxDim = GameMetadataService::kImageDimCard,
                   GameMetadataService::ImagePriority priority =
                       GameMetadataService::ImagePriority::Visible) {
    if (!image)
        return;
    if (!service || url.empty()) {
        image->resetArtwork();
        state->pending = false;
        return;
    }
    const int requestDim = streamInstallActive()
        ? std::min(maxDim, kStreamInstallPreviewDim)
        : maxDim;
    // UI_PLAN F6: memory-cache hit → texture in the first frame, skipping
    // the worker queue (disk read + decode) and the placeholder flash.
    if (GameMetadataService::ImageData cached =
            service->cachedImage(url, requestDim)) {
        state->pending = false;
        std::shared_ptr<const std::vector<uint8_t>> pixels(
            cached, &cached->pixels);
        image->setRgbaNow(std::move(pixels), cached->width,
                          cached->height, [state, generation] {
                              return state->generation.load() == generation;
                          });
        return;
    }
    image->resetArtwork();
    state->pending = true;
    image->setRgbaAsync([service, url, state, generation, requestDim, priority](
        std::function<void(std::shared_ptr<const std::vector<uint8_t>>,
                           int, int)> done) {
        service->requestImage(url, [done, state, generation](
            GameMetadataService::ImageData bytes) {
            if (state->generation.load() != generation) {
                done(nullptr, 0, 0);
                return;
            }
            state->pending = false;
            if (!bytes || bytes->pixels.empty()) {
                done(nullptr, 0, 0);
                return;
            }
            std::shared_ptr<const std::vector<uint8_t>> pixels(
                bytes, &bytes->pixels);
            done(std::move(pixels), bytes->width, bytes->height);
        }, requestDim, priority, [state, generation] {
            return state->generation.load() == generation;
        });
    }, [state, generation] {
        return state->generation.load() == generation;
    });
}

inline void loadImageInto(AsyncRgbaImage* image, GameMetadataService* service,
                   const std::string& url,
                   int maxDim = GameMetadataService::kImageDimCard,
                   GameMetadataService::ImagePriority priority =
                       GameMetadataService::ImagePriority::Visible) {
    auto state = std::make_shared<ImageRequestState>();
    uint64_t generation = ++state->generation;
    loadImageInto(image, service, url, state, generation, maxDim, priority);
}

inline void setArtworkUrl(AsyncRgbaImage* image, GameMetadataService* service,
                   const std::string& url, std::string& currentUrl,
                   const std::shared_ptr<ImageRequestState>& state,
                   int maxDim = GameMetadataService::kImageDimCard,
                   GameMetadataService::ImagePriority priority =
                       GameMetadataService::ImagePriority::Visible) {
    if (currentUrl == url &&
        (image->hasArtwork() || state->pending.load()))
        return;
    currentUrl = url;
    uint64_t generation = ++state->generation;
    loadImageInto(image, service, url, state, generation, maxDim, priority);
}

}  // namespace pipensx::ui
