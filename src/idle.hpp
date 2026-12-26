#pragma once
#include "imap.hpp"
#include <functional>

namespace mailapp {
// IMAP IDLE watcher: one dedicated connection per account waits for server
// pushes (RFC 2177). It starts only when the account explicitly sets
// `idle = true` and the server advertises IDLE in its CAPABILITY response.
// libcurl cannot send DONE on a blocking custom request, so each cycle ends by
// dropping the connection and entering IDLE again. Pushed changes mark the
// mailbox stale so the next page request refreshes without waiting for the
// normal refresh interval.
class IdleWatcher final : public MailWatcher {
public:
    IdleWatcher(const Config& config, std::function<void()> onChange)
        : config_(config), onChange_(std::move(onChange)) {}
    ~IdleWatcher() override { stop(); }
    IdleWatcher(const IdleWatcher&) = delete;
    IdleWatcher& operator=(const IdleWatcher&) = delete;

    void start() override {
        if (thread_.joinable()) return;
        thread_ = std::thread([this] { run(); });
    }
    void stop() override {
        stopping_ = true;
        if (thread_.joinable()) thread_.join();
    }

private:
    // Renew IDLE well before the usual 29-minute server-side inactivity timeout.
    static constexpr int kCycleSeconds = 900;
    struct Sink {
        IdleWatcher* watcher;
        std::string pending;
    };
    Config config_;
    std::function<void()> onChange_;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
    bool reportedListening_ = false;
    bool listening_ = false;

    static std::size_t receive(char* data, std::size_t size, std::size_t count, void* context) noexcept {
        auto* sink = static_cast<Sink*>(context);
        try { sink->pending.append(data, size * count); }
        catch (...) { return 0; }
        std::size_t end;
        while ((end = sink->pending.find('\n')) != std::string::npos) {
            auto line = trim(sink->pending.substr(0, end));
            sink->pending.erase(0, end + 1);
            try { sink->watcher->observe(line); } catch (...) {}
        }
        return size * count;
    }
    static int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return static_cast<IdleWatcher*>(context)->stopping_ ? 1 : 0;
    }
    void observe(const std::string& line) {
        if (starts(line, "+")) {
            // Only pushes after "+ idling" are mailbox changes; SELECT on the
            // same connection also reports an untagged "* n EXISTS" first.
            listening_ = true;
            if (!reportedListening_) {
                reportedListening_ = true;
                log("INFO", config_.section + " / " + config_.mailbox + ": IMAP IDLE listening for new mail");
            }
            return;
        }
        if (!listening_) return;
        static const std::regex change(R"(^\* [0-9]+ (?:EXISTS|RECENT|EXPUNGE|FETCH)\b)", std::regex::icase);
        if (std::regex_search(line, change)) {
            log("INFO", config_.section + " / " + config_.mailbox + ": IMAP IDLE notified: " + redact(line, config_.password));
            onChange_();
        }
    }
    bool idleSupported() {
        auto raw = requestImap(config_, "CAPABILITY", 262144);
        // Close the capability connection right away; IDLE cycles use fresh handles.
        try { requestImap(config_, "LOGOUT", 65536); } catch (...) {}
        std::istringstream lines(raw);
        std::string line;
        while (std::getline(lines, line)) {
            line = lower(trim(line));
            if (!starts(line, "* capability")) continue;
            std::istringstream tokens(line.substr(12));
            std::string token;
            while (tokens >> token) if (token == "idle") return true;
        }
        return false;
    }
    int idleOnce() {
        listening_ = false;
        CURL* curl = curl_easy_init();
        if (!curl) throw std::runtime_error("Cannot create libcurl request");
        struct Cleanup { CURL* handle; ~Cleanup() { curl_easy_cleanup(handle); } } cleanup{curl};
        auto host = config_.server;
        if (host.find(':') != std::string::npos && host.front() != '[') host = '[' + host + ']';
        auto url = std::string(config_.security == "ssl" ? "imaps://" : "imap://") + host + ':' + std::to_string(config_.imapPort) + '/' + urlEncode(config_.mailbox);
        char error[CURL_ERROR_SIZE]{};
        Sink sink{this, {}};
        auto set = [&](CURLoption key, auto value) {
            auto status = curl_easy_setopt(curl, key, value);
            if (status != CURLE_OK) throw std::runtime_error("Cannot configure libcurl: " + std::string(curl_easy_strerror(status)));
        };
        set(CURLOPT_URL, url.c_str());
        set(CURLOPT_USERNAME, config_.username.c_str());
        set(CURLOPT_PASSWORD, config_.password.c_str());
        set(CURLOPT_CUSTOMREQUEST, "IDLE");
        if (lower(config_.proxy) == "none") set(CURLOPT_PROXY, "");
        else if (!config_.proxy.empty()) set(CURLOPT_PROXY, config_.proxy.c_str());
        auto noProxy = noProxyList();
        set(CURLOPT_NOPROXY, noProxy.c_str());
        set(CURLOPT_NOSIGNAL, 1L);
        set(CURLOPT_CONNECTTIMEOUT, static_cast<long>(std::min(10, config_.timeoutSeconds)));
        set(CURLOPT_TIMEOUT, static_cast<long>(kCycleSeconds));
        set(CURLOPT_USE_SSL, static_cast<long>(config_.security == "none" ? CURLUSESSL_NONE : CURLUSESSL_ALL));
        set(CURLOPT_SSL_VERIFYPEER, 1L);
        set(CURLOPT_SSL_VERIFYHOST, 2L);
        set(CURLOPT_ERRORBUFFER, error);
        set(CURLOPT_HEADERFUNCTION, receive);
        set(CURLOPT_HEADERDATA, &sink);
        set(CURLOPT_WRITEFUNCTION, receive);
        set(CURLOPT_WRITEDATA, &sink);
        set(CURLOPT_NOPROGRESS, 0L);
        set(CURLOPT_XFERINFOFUNCTION, progress);
        set(CURLOPT_XFERINFODATA, this);
        auto status = curl_easy_perform(curl);
        if (stopping_) return 0;
        if (status == CURLE_OPERATION_TIMEDOUT || status == CURLE_OK) return 1;
        std::string detail = error[0] ? error : curl_easy_strerror(status);
        log("WARN", config_.section + " / " + config_.mailbox + ": IMAP IDLE disconnected: " +
            redact(redact(trim(detail), config_.password), config_.proxy));
        return 2;
    }
    void run() {
        bool supported = false;
        try { supported = idleSupported(); }
        catch (const std::exception& e) {
            if (!stopping_) log("WARN", config_.section + ": IMAP IDLE capability check failed: " + redact(redact(e.what(), config_.password), config_.proxy));
            return;
        }
        if (stopping_) return;
        if (!supported) {
            log("INFO", config_.section + ": IMAP server does not advertise IDLE; using request-driven refresh");
            return;
        }
        log("INFO", config_.section + ": IMAP IDLE enabled for " + config_.mailbox);
        while (!stopping_) {
            int outcome = 1;
            try { outcome = idleOnce(); }
            catch (const std::exception& e) {
                if (stopping_) break;
                log("WARN", config_.section + ": IMAP IDLE error: " + redact(redact(e.what(), config_.password), config_.proxy));
                outcome = 2;
            }
            if (stopping_) break;
            auto delay = outcome == 2 ? 5000 : 300;
            for (int waited = 0; waited < delay && !stopping_; waited += 100)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
};
}
