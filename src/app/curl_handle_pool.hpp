#pragma once

#include <curl/curl.h>

#include <array>
#include <cstddef>
#include <mutex>

namespace pipensx {

// Thread-safe pool of reusable CURL* easy handles. Keeps TCP/TLS/DNS caches
// warm across consecutive requests while bounding Switch socket usage via
// CURLOPT_MAXCONNECTS. Each caller holds exclusive ownership of a leased
// handle; curl_easy_reset() clears request-specific options and stack
// callback pointers on release while preserving the connection cache.
template <size_t kCapacity = 2>
class CurlHandlePool {
public:
    class Lease {
    public:
        Lease(CurlHandlePool& pool, CURL* curl) : pool_(&pool), curl_(curl) {}
        ~Lease() {
            if (curl_)
                pool_->release(curl_);
        }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : pool_(other.pool_), curl_(other.curl_) {
            other.curl_ = nullptr;
        }
        Lease& operator=(Lease&&) = delete;

        CURL* get() const { return curl_; }
        explicit operator bool() const { return curl_ != nullptr; }

    private:
        CurlHandlePool* pool_;
        CURL* curl_;
    };

    ~CurlHandlePool() {
        for (CURL* curl : idle_) {
            if (curl)
                curl_easy_cleanup(curl);
        }
    }

    Lease acquire() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (CURL*& slot : idle_) {
                if (!slot)
                    continue;
                CURL* handle = slot;
                slot = nullptr;
                return Lease(*this, handle);
            }
        }
        return Lease(*this, curl_easy_init());
    }

    void release(CURL* curl) {
        if (!curl)
            return;
        // Clear request-specific options and pointers to stack callbacks, but
        // retain libcurl's reusable connections and DNS/TLS session caches.
        curl_easy_reset(curl);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (CURL*& slot : idle_) {
                if (slot)
                    continue;
                slot = curl;
                return;
            }
        }
        curl_easy_cleanup(curl);
    }

private:
    std::mutex mutex_;
    std::array<CURL*, kCapacity> idle_{};
};

} // namespace pipensx
