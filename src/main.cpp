#include <cctype>
#include <functional>
#include <random>
#include <set>
#include "backend.hpp"
#include "platform.hpp"
#include "../third_party/httplib.h"
#include "../third_party/json.hpp"

namespace mailapp {
using Json = nlohmann::json;

inline Json itemJson(const MailItem& item) {
    return {{"uid", std::to_string(item.uid)}, {"subject", item.subject}, {"from", item.from},
            {"sender", item.sender}, {"to", item.to}, {"date", item.date},
            {"seen", item.seen}, {"size", item.size}};
}
inline Json capabilitiesJson(const Config& c) {
    const auto& backend = mailBackend(c);
    return {{"protocol", backend.protocol()}, {"search", backend.supportsSearch()},
            {"folders", backend.supportsFolders()}, {"seen", backend.supportsSeenState()},
            {"push", backend.supportsPush()}};
}
inline Json accountJson(const Config& c) {
    return {{"section", c.section}, {"name", c.name}, {"account", c.username},
            {"password_set", !c.password.empty()},
            {"protocol", c.protocol}, {"capabilities", capabilitiesJson(c)},
            {"mailbox", c.protocol == "pop3" ? std::string("INBOX") : c.mailbox},
            {"server", c.server}, {"port", c.imapPort},
            {"security", c.security}, {"proxy", c.proxy},
            {"refresh_interval", c.refreshSeconds},
            {"max_message_mb", c.maxMessageMb}, {"max_attachment_mb", c.maxAttachmentMb}, {"timeout", c.timeoutSeconds},
            {"load_remote_images", c.loadRemoteImages}, {"idle", c.idle},
            {"high_fidelity", c.highFidelity}, {"ready", c.ready()}};
}
inline void respond(httplib::Response& response, const Json& value, int status = 200) {
    response.status = status;
    response.set_content(value.dump(-1, ' ', false, Json::error_handler_t::replace), "application/json; charset=utf-8");
}
inline std::string emlFilename(const std::string& subject, std::uint64_t uid) {
    std::string name;
    for (unsigned char c : subject) {
        // Drop path separators, control characters and characters invalid in Windows file names.
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') continue;
        if (name.size() >= 80 && (c & 0xc0) != 0x80) break;
        name.push_back(static_cast<char>(c));
    }
    while (!name.empty() && (name.front() == ' ' || name.front() == '.')) name.erase(name.begin());
    while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back();
    return (name.empty() ? "message-" + std::to_string(uid) : name) + ".eml";
}
// RFC 6266 header: plain ASCII names go into filename="...", everything else keeps the
// UTF-8 percent-encoded filename* and uses a predictable ASCII fallback name.
inline std::string downloadDisposition(const std::string& filename, const std::string& fallback) {
    bool plain = !filename.empty();
    for (unsigned char c : filename)
        if (c < 0x20 || c > 0x7e || c == '"' || c == '\\' || c == ';') { plain = false; break; }
    return "attachment; filename=\"" + (plain ? filename : fallback) + "\"; filename*=UTF-8''" + urlEncode(filename);
}

// Number of messages loaded per page. The latest page is returned first and
// older pages are requested with the before_uid cursor.
inline constexpr std::size_t kPageSize = 50;
inline constexpr std::size_t kMaxPageLimit = 500;
inline constexpr const char* kAccountNotConfigured = "Configure the mail account first";

struct MailboxCache {
    std::mutex mutex;
    std::mutex refreshMutex, searchMutex;
    // Complete descending UID lists for the folder and the active search.
    std::vector<std::uint64_t> ids, searchIds;
    // Headers are fetched page by page and shared by the folder and search views.
    std::map<std::uint64_t, MailItem> headers;
    bool refreshing = false, searchValid = false;
    std::atomic<bool> stale{false};
    std::chrono::steady_clock::time_point lastRefresh{}, searchStamp{}, errorStamp{};
    std::string error, lastSuccess, searchQuery, searchError;
};

inline bool sameAccountConfig(const Config& a, const Config& b) {
    return a.section == b.section && a.name == b.name && a.protocol == b.protocol && a.server == b.server && a.username == b.username &&
           a.password == b.password && a.proxy == b.proxy && a.security == b.security && a.mailbox == b.mailbox &&
           a.imapPort == b.imapPort && a.refreshSeconds == b.refreshSeconds &&
           a.maxMessageMb == b.maxMessageMb && a.timeoutSeconds == b.timeoutSeconds &&
           a.maxAttachmentMb == b.maxAttachmentMb && a.loadRemoteImages == b.loadRemoteImages &&
           a.idle == b.idle && a.highFidelity == b.highFidelity;
}

struct AccountState {
    using Redactor = std::function<std::string(const std::string&)>;
    Redactor redact;
    mutable std::mutex configMutex;
    Config config;
    std::mutex cachesMutex;
    std::map<std::string, std::shared_ptr<MailboxCache>> caches;
    std::mutex foldersMutex;
    Json foldersCache = Json::object();
    std::chrono::steady_clock::time_point foldersStamp{};
    std::uint64_t foldersGeneration = 0;
    std::mutex jobsMutex;
    std::condition_variable jobsSignal;
    std::thread refreshWorker;
    std::string queuedMailbox;
    bool queuedForce = false, stopping = false;
    std::mutex watcherMutex;
    std::unique_ptr<MailWatcher> watcher;

    AccountState(Redactor redactor, Config c) : redact(std::move(redactor)), config(std::move(c)) {
        cacheFor(config.mailbox);
    }
    ~AccountState() { stop(); }
    AccountState(const AccountState&) = delete;
    AccountState& operator=(const AccountState&) = delete;

    Config configSnapshot() const {
        std::lock_guard<std::mutex> lock(configMutex);
        return config;
    }
    std::shared_ptr<MailboxCache> cacheFor(const std::string& mailbox) {
        auto key = lower(mailbox);
        std::lock_guard<std::mutex> lock(cachesMutex);
        auto& slot = caches[key];
        if (!slot) slot = std::make_shared<MailboxCache>();
        return slot;
    }
    Config scopedConfig(const std::string& mailbox) const {
        Config copy = configSnapshot();
        copy.mailbox = mailbox;
        return copy;
    }

    void performRefresh(const std::string& mailbox, bool force) {
        auto cfg = scopedConfig(mailbox);
        auto cache = cacheFor(mailbox);
        std::lock_guard<std::mutex> serialize(cache->refreshMutex);
        auto stale = cache->stale.exchange(false);
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            // An IMAP IDLE push marks the mailbox stale and refreshes at once,
            // even when the configured interval has not elapsed yet.
            if (!force && !stale && std::chrono::steady_clock::now() - cache->lastRefresh < std::chrono::seconds(cfg.refreshSeconds)) return;
            cache->refreshing = true;
        }
        auto began = std::chrono::steady_clock::now();
        std::vector<std::uint64_t> ids;
        std::vector<MailItem> firstPage;
        std::string failure;
        try {
            log("INFO", "Refreshing " + cfg.section + " / " + mailbox + " at " + cfg.server + ':' + std::to_string(cfg.imapPort));
            // Only the message ID list is refreshed here; headers of the newest page
            // are fetched now and older pages are fetched on demand when the user loads more.
            const auto& backend = mailBackend(cfg);
            ids = backend.messageIds(cfg);
            std::vector<std::uint64_t> page(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(std::min(ids.size(), kPageSize)));
            std::vector<std::uint64_t> missing;
            {
                std::lock_guard<std::mutex> lock(cache->mutex);
                for (auto uid : page) if (!cache->headers.count(uid)) missing.push_back(uid);
            }
            if (!missing.empty()) firstPage = backend.headersForIds(cfg, missing);
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
            log("INFO", cfg.section + " / " + mailbox + " refreshed: " + std::to_string(ids.size()) + " messages, " +
                std::to_string(missing.size()) + " headers fetched (" + std::to_string(elapsed) + " ms)");
        } catch (const std::exception& e) {
            failure = redact(e.what());
            log("ERROR", cfg.section + " / " + mailbox + ": " + failure);
        }
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            cache->refreshing = false;
            if (failure.empty()) {
                cache->ids = std::move(ids);
                for (const auto& item : firstPage) cache->headers[item.uid] = item;
                pruneHeaders(*cache);
                // A success only clears errors older than itself: a refresh that
                // started before another one failed must not hide that failure.
                if (began >= cache->errorStamp) cache->error.clear();
                cache->lastSuccess = timestamp();
            } else {
                cache->error = std::move(failure);
                cache->errorStamp = began;
            }
            // Both success and failure count as a refresh so a slow or broken
            // server is not hammered on every 2-second page poll.
            cache->lastRefresh = std::chrono::steady_clock::now();
        }
    }
    static void pruneHeaders(MailboxCache& cache) {
        std::set<std::uint64_t> keep(cache.ids.begin(), cache.ids.end());
        if (cache.searchValid) keep.insert(cache.searchIds.begin(), cache.searchIds.end());
        for (auto it = cache.headers.begin(); it != cache.headers.end();) {
            if (keep.count(it->first)) ++it;
            else it = cache.headers.erase(it);
        }
    }
    // Fetches headers that are not cached yet for the requested UIDs, then
    // returns the cached items in the same order. A FETCH runs under refreshMutex
    // so concurrent page loads and refreshes never duplicate one, while a page
    // whose headers are already cached never waits for a background refresh.
    std::vector<MailItem> headersFor(const std::string& mailbox, const Config& cfg, const std::vector<std::uint64_t>& slice) {
        auto cache = cacheFor(mailbox);
        std::vector<std::uint64_t> missing;
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            for (auto uid : slice) if (!cache->headers.count(uid)) missing.push_back(uid);
        }
        if (!missing.empty() && cfg.ready()) {
            std::lock_guard<std::mutex> serialize(cache->refreshMutex);
            // Recheck under the lock: a refresh that just finished may have cached them.
            {
                std::lock_guard<std::mutex> lock(cache->mutex);
                missing.clear();
                for (auto uid : slice) if (!cache->headers.count(uid)) missing.push_back(uid);
            }
            if (!missing.empty()) {
                auto fetched = mailBackend(cfg).headersForIds(cfg, missing);
                std::lock_guard<std::mutex> lock(cache->mutex);
                for (const auto& item : fetched) cache->headers[item.uid] = item;
            }
        }
        std::vector<MailItem> items;
        std::lock_guard<std::mutex> lock(cache->mutex);
        items.reserve(slice.size());
        for (auto uid : slice) {
            auto found = cache->headers.find(uid);
            if (found != cache->headers.end()) items.push_back(found->second);
        }
        return items;
    }
    // Queues one refresh on the account's long-lived worker. Keeping a single worker
    // lets its thread-local IMAP session stay logged in across refreshes, and the
    // caller never waits for a slow or unreachable server.
    void queueRefresh(const std::string& mailbox, bool force) {
        auto cfg = configSnapshot();
        if (!cfg.ready()) return;
        {
            std::lock_guard<std::mutex> lock(jobsMutex);
            if (stopping) return;
            if (!refreshWorker.joinable()) refreshWorker = std::thread([this] { refreshLoop(); });
            queuedMailbox = mailbox.empty() ? cfg.mailbox : mailbox;
            queuedForce = queuedForce || force;
        }
        jobsSignal.notify_one();
    }
    // The last queued mailbox wins and a forced request stays forced; performRefresh
    // re-checks the interval itself, so a redundant wakeup costs nothing.
    void refreshLoop() {
        for (;;) {
            std::string mailbox;
            bool force = false;
            {
                std::unique_lock<std::mutex> lock(jobsMutex);
                jobsSignal.wait(lock, [this] { return stopping || !queuedMailbox.empty(); });
                if (stopping) return;
                mailbox = queuedMailbox;
                queuedMailbox.clear();
                force = queuedForce;
                queuedForce = false;
            }
            try { performRefresh(mailbox, force); } catch (...) {}
        }
    }
    // Starts the interval-driven refresh on that worker instead of waiting for it, so
    // page requests answer from the cache while the mailbox is being read.
    // Returns whether a refresh is in flight after the call.
    bool requestBackgroundRefresh(const std::string& mailbox) {
        auto cfg = scopedConfig(mailbox);
        if (!cfg.ready()) return false;
        auto cache = cacheFor(mailbox);
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            if (cache->refreshing) return true;
            if (!cache->stale && std::chrono::steady_clock::now() - cache->lastRefresh < std::chrono::seconds(cfg.refreshSeconds))
                return false;
        }
        queueRefresh(mailbox, false);
        return true;
    }
    std::pair<std::vector<std::uint64_t>, std::string> searchIds(const std::string& mailbox, const std::string& query) {
        auto cfg = scopedConfig(mailbox);
        auto cache = cacheFor(mailbox);
        std::lock_guard<std::mutex> serialize(cache->searchMutex);
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            if (cache->searchValid && cache->searchQuery == query && cache->searchStamp >= cache->lastRefresh)
                return {cache->searchIds, cache->searchError};
        }
        std::vector<std::uint64_t> found;
        std::string failure;
        try {
            if (!mailBackend(cfg).supportsSearch()) throw UnsupportedOperation("Search is not supported for POP3 accounts");
            found = mailBackend(cfg).searchIds(cfg, query);
        } catch (const std::exception& e) {
            failure = redact(e.what());
            log("ERROR", cfg.section + " / " + mailbox + " search: " + failure);
        }
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            cache->searchIds = found;
            cache->searchQuery = query;
            cache->searchError = failure;
            cache->searchStamp = std::chrono::steady_clock::now();
            cache->searchValid = true;
            pruneHeaders(*cache);
        }
        return {std::move(found), std::move(failure)};
    }
    bool setSeen(const std::string& mailbox, std::uint64_t uid, bool seen) {
        auto cfg = scopedConfig(mailbox);
        if (!cfg.ready()) throw std::runtime_error(kAccountNotConfigured);
        if (!mailBackend(cfg).supportsSeenState())
            throw UnsupportedOperation("Read state is not supported for POP3 accounts");
        auto cache = cacheFor(mailbox);
        // Serialize with refreshes so an in-flight refresh cannot write back the old flag.
        std::lock_guard<std::mutex> serialize(cache->refreshMutex);
        mailBackend(cfg).markSeen(cfg, uid, seen);
        std::lock_guard<std::mutex> lock(cache->mutex);
        auto found = cache->headers.find(uid);
        if (found == cache->headers.end()) return false;
        found->second.seen = seen;
        return true;
    }
    Json folders(bool force) {
        std::uint64_t generation;
        {
            std::lock_guard<std::mutex> lock(foldersMutex);
            if (!force && !foldersCache.empty() &&
                std::chrono::steady_clock::now() - foldersStamp < std::chrono::seconds(60)) return foldersCache;
            generation = foldersGeneration;
        }
        auto cfg = configSnapshot();
        auto list = mailBackend(cfg).folders(cfg);
        Json folders = Json::array();
        for (const auto& folder : list.folders) folders.push_back({{"name", folder.name}, {"attributes", folder.attributes}});
        Json result = {{"delimiter", list.delimiter}, {"folders", std::move(folders)}};
        {
            std::lock_guard<std::mutex> lock(foldersMutex);
            if (generation == foldersGeneration) {
                foldersCache = result;
                foldersStamp = std::chrono::steady_clock::now();
                return foldersCache;
            }
        }
        return result;
    }
    void stopWatcher() {
        std::unique_ptr<MailWatcher> old;
        {
            std::lock_guard<std::mutex> lock(watcherMutex);
            old = std::move(watcher);
        }
        if (old) old->stop();
    }
    void replaceWatcher(const Config& cfg) {
        stopWatcher();
        if (!cfg.idle || !cfg.ready()) return;
        const auto& backend = mailBackend(cfg);
        if (!backend.supportsPush()) return;
        auto fresh = backend.createWatcher(cfg, [this] {
            cacheFor(configSnapshot().mailbox)->stale = true;
        });
        if (!fresh) return;
        {
            std::lock_guard<std::mutex> lock(watcherMutex);
            watcher = std::move(fresh);
        }
        watcher->start();
    }
    void start() {
        auto cfg = configSnapshot();
        if (!cfg.ready()) return;
        queueRefresh(cfg.mailbox, true);
        replaceWatcher(cfg);
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(jobsMutex);
            stopping = true;
        }
        jobsSignal.notify_all();
        stopWatcher();
        if (refreshWorker.joinable()) refreshWorker.join();
    }
    // Applies an edited account without restarting: connection changes drop
    // cached mail and refetch in the background, while display-only options
    // take effect on the next request.
    void applyConfig(Config next) {
        auto old = configSnapshot();
        if (sameAccountConfig(old, next)) return;
        {
            std::lock_guard<std::mutex> lock(configMutex);
            config = next;
        }
        bool connectionChanged = old.protocol != next.protocol || old.server != next.server ||
            old.imapPort != next.imapPort || old.username != next.username || old.password != next.password ||
            old.security != next.security || old.proxy != next.proxy || old.mailbox != next.mailbox;
        if (connectionChanged) {
            {
                std::lock_guard<std::mutex> lock(cachesMutex);
                caches.clear();
            }
            {
                std::lock_guard<std::mutex> lock(foldersMutex);
                foldersCache = Json::object();
                foldersStamp = {};
                ++foldersGeneration;
            }
        }
        bool watcherChanged = connectionChanged || old.idle != next.idle || old.timeoutSeconds != next.timeoutSeconds;
        if (watcherChanged) replaceWatcher(next);
        if (next.ready() && (connectionChanged || !old.ready())) queueRefresh(next.mailbox, true);
    }
};

class MailService {
    mutable std::mutex appMutex;
    std::shared_ptr<const AppConfig> app_;
    mutable std::mutex statesMutex;
    std::vector<std::shared_ptr<AccountState>> states_;

    std::string redactText(const std::string& text) const {
        std::lock_guard<std::mutex> lock(appMutex);
        return app_->redactAll(text);
    }
    std::shared_ptr<AccountState> makeState(const Config& account) {
        return std::make_shared<AccountState>([this](const std::string& text) { return redactText(text); }, account);
    }
    std::shared_ptr<AccountState> find(const std::string& section) const {
        auto target = lower(section);
        std::lock_guard<std::mutex> lock(statesMutex);
        for (const auto& state : states_) {
            if (lower(state->configSnapshot().section) == target) return state;
        }
        return nullptr;
    }
    std::vector<std::shared_ptr<AccountState>> statesSnapshot() const {
        std::lock_guard<std::mutex> lock(statesMutex);
        return states_;
    }
public:
    explicit MailService(AppConfig config) {
        auto initial = std::make_shared<const AppConfig>(std::move(config));
        for (const auto& account : initial->accounts) states_.push_back(makeState(account));
        app_ = std::move(initial);
    }
    ~MailService() { stop(); }
    void start() { for (const auto& state : statesSnapshot()) state->start(); }
    void stop() { for (const auto& state : statesSnapshot()) state->stop(); }
    std::string redact(const std::string& text) const { return redactText(text); }
    void apply(AppConfig next) {
        auto nextApp = std::make_shared<const AppConfig>(std::move(next));
        {
            std::lock_guard<std::mutex> lock(appMutex);
            app_ = nextApp;
        }
        std::vector<std::shared_ptr<AccountState>> toStart, toStop, updated;
        {
            std::lock_guard<std::mutex> lock(statesMutex);
            for (const auto& account : nextApp->accounts) {
                std::shared_ptr<AccountState> existing;
                for (const auto& state : states_) {
                    if (lower(state->configSnapshot().section) == lower(account.section)) { existing = state; break; }
                }
                if (existing) {
                    existing->applyConfig(account);
                    updated.push_back(existing);
                } else {
                    auto created = makeState(account);
                    updated.push_back(created);
                    toStart.push_back(created);
                }
            }
            for (const auto& state : states_) {
                if (std::find(updated.begin(), updated.end(), state) == updated.end()) toStop.push_back(state);
            }
            states_ = std::move(updated);
        }
        for (const auto& state : toStop) state->stop();
        for (const auto& state : toStart) state->start();
    }
    bool has(const std::string& section) const { return find(section) != nullptr; }
    bool requestRefresh(const std::string& section, const std::string& mailbox) {
        if (section.empty()) {
            bool any = false;
            for (const auto& state : statesSnapshot()) {
                auto cfg = state->configSnapshot();
                if (!cfg.ready()) continue;
                state->performRefresh(mailbox.empty() ? cfg.mailbox : mailbox, true);
                any = true;
            }
            return any;
        }
        auto state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto cfg = state->configSnapshot();
        if (!cfg.ready()) return false;
        state->performRefresh(mailbox.empty() ? cfg.mailbox : mailbox, true);
        return true;
    }
    Json folders(const std::string& section, bool force) {
        auto state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto result = state->folders(force);
        result["section"] = state->configSnapshot().section;
        return result;
    }
    // Called only by GET /api/messages: answers from the cache at once and starts a
    // background refresh when refresh_interval elapsed, so the page never waits for
    // the mail server. Returns one page of the descending UID list; pass before_uid
    // to load older messages and limit to ask for the already loaded window on polls.
    Json snapshot(const std::string& section, const std::string& mailbox, const std::string& query,
                  std::uint64_t beforeUid, std::size_t limit) {
        auto state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto cfg = state->configSnapshot();
        auto target = mailbox.empty() ? cfg.mailbox : mailbox;
        if (cfg.protocol == "pop3") target = "INBOX";
        const auto& backend = mailBackend(cfg);
        bool refreshStarted = state->requestBackgroundRefresh(target);
        auto cache = state->cacheFor(target);
        std::vector<std::uint64_t> ids;
        std::string searchError;
        if (!query.empty() && cfg.ready()) {
            auto result = state->searchIds(target, query);
            ids = std::move(result.first);
            searchError = std::move(result.second);
        }
        bool refreshing, configured = cfg.ready();
        std::string lastSuccess, error;
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            if (query.empty() || !cfg.ready()) ids = cache->ids;
            refreshing = cache->refreshing || refreshStarted;
            lastSuccess = cache->lastSuccess;
            error = searchError.empty() ? cache->error : searchError;
        }
        // ids is ordered newest first. With before_uid, the page starts right
        // after the cursor; IMAP UIDs grow with arrival so a vanished cursor
        // falls back to numeric order, while POP3 ids are UIDL hashes.
        std::size_t start = 0;
        if (beforeUid) {
            auto found = std::find(ids.begin(), ids.end(), beforeUid);
            if (found != ids.end()) {
                start = static_cast<std::size_t>(found - ids.begin()) + 1;
            } else if (std::is_sorted(ids.begin(), ids.end(), std::greater<std::uint64_t>())) {
                auto lower = std::lower_bound(ids.begin(), ids.end(), beforeUid,
                    [](std::uint64_t uid, std::uint64_t value) { return uid > value; });
                start = static_cast<std::size_t>(lower - ids.begin());
            }
        }
        auto pageLimit = limit ? limit : kPageSize;
        auto count = std::min(pageLimit, ids.size() - start);
        std::vector<std::uint64_t> slice(ids.begin() + static_cast<std::ptrdiff_t>(start),
                                         ids.begin() + static_cast<std::ptrdiff_t>(start + count));
        auto view = state->headersFor(target, cfg, slice);
        bool hasMore = start + count < ids.size();
        auto items = Json::array();
        for (const auto& item : view) items.push_back(itemJson(item));
        auto accounts = Json::array();
        {
            std::lock_guard<std::mutex> lock(appMutex);
            for (const auto& account : app_->accounts) accounts.push_back(accountJson(account));
        }
        return {{"configured", configured}, {"account", cfg.username},
                {"section", cfg.section}, {"mailbox", target}, {"query", query},
                {"protocol", backend.protocol()}, {"capabilities", capabilitiesJson(cfg)},
                {"refresh_interval", cfg.refreshSeconds},
                {"refreshing", refreshing}, {"last_success", lastSuccess}, {"error", error},
                {"total", ids.size()}, {"has_more", hasMore},
                {"messages", std::move(items)}, {"accounts", std::move(accounts)}};
    }
    // Called only while the browser has new-mail notifications enabled: refreshes
    // each ready account with the same interval rule as the list and returns its
    // newest five headers so the page can detect new UIDs without viewing it.
    Json notifications() {
        auto states = statesSnapshot();
        Json accounts = Json::array();
        for (const auto& state : states) {
            auto cfg = state->configSnapshot();
            if (!cfg.ready()) continue;
            auto target = cfg.protocol == "pop3" ? std::string("INBOX") : cfg.mailbox;
            auto cache = state->cacheFor(target);
            std::vector<std::uint64_t> ids;
            std::string error, lastSuccess;
            bool refreshing = false;
            try {
                state->performRefresh(target, false);
                {
                    std::lock_guard<std::mutex> lock(cache->mutex);
                    ids = cache->ids;
                    error = cache->error;
                    lastSuccess = cache->lastSuccess;
                    refreshing = cache->refreshing;
                }
                std::vector<std::uint64_t> slice(ids.begin(),
                    ids.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(ids.size(), 5)));
                auto view = state->headersFor(target, cfg, slice);
                auto messages = Json::array();
                for (const auto& item : view) {
                    messages.push_back({{"uid", std::to_string(item.uid)}, {"subject", item.subject},
                                        {"from", item.from}, {"date", item.date}, {"seen", item.seen}});
                }
                accounts.push_back({{"section", cfg.section}, {"name", cfg.name}, {"account", cfg.username},
                                    {"mailbox", target}, {"total", ids.size()}, {"error", error},
                                    {"refreshing", refreshing}, {"last_success", lastSuccess},
                                    {"messages", std::move(messages)}});
            } catch (const std::exception& e) {
                error = redactText(e.what());
                log("ERROR", cfg.section + " / notifications: " + error);
                accounts.push_back({{"section", cfg.section}, {"name", cfg.name}, {"account", cfg.username},
                                    {"mailbox", target}, {"total", 0}, {"error", error},
                                    {"messages", Json::array()}});
            }
        }
        return {{"accounts", std::move(accounts)}};
    }
    Json settings() const {
        Json http, accounts = Json::array();
        {
            std::lock_guard<std::mutex> lock(appMutex);
            const auto& cfg = *app_;
            http = {{"port", cfg.httpPort}, {"allow_remote", cfg.allowRemote},
                    {"access_password_set", !cfg.accessPassword.empty()},
                    {"bind", cfg.bindAddress}, {"open_browser", cfg.openBrowser}};
            for (const auto& account : cfg.accounts) accounts.push_back(accountJson(account));
        }
        return {{"http", http}, {"accounts", accounts}};
    }
    Json message(const std::string& section, const std::string& mailbox, std::uint64_t uid) const {
        auto state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto cfg = state->configSnapshot();
        if (!cfg.ready()) throw std::runtime_error(kAccountNotConfigured);
        auto scoped = cfg;
        scoped.mailbox = mailbox.empty() ? cfg.mailbox : mailbox;
        log("INFO", "Reading message UID " + std::to_string(uid) + " from " + scoped.section + " / " + scoped.mailbox);
        const auto& backend = mailBackend(scoped);
        auto parts = backend.bodyStructure(scoped, uid);
        if (parts.empty()) throw std::runtime_error("Message has no readable body parts");
        auto bodyLimit = static_cast<std::uint64_t>(scoped.maxMessageMb) * 1024 * 1024;
        std::uint64_t planned = 0;
        std::vector<std::string> sections;
        for (const auto& part : parts) {
            if (!part.bodyText && !part.inlineImage) continue;
            // Attachment octets are excluded: max_message_mb only limits what is downloaded to read.
            if (part.size > bodyLimit || planned > bodyLimit - part.size)
                throw std::runtime_error("Message body and inline images exceed max_message_mb in config.ini");
            planned += part.size;
            sections.push_back(part.section);
        }
        auto headerRaw = backend.headerFields(scoped, uid);
        auto literals = backend.partLiterals(scoped, uid, sections, static_cast<std::size_t>(bodyLimit));
        MessageBody body;
        buildMessageBody(parts, literals, body);
        auto attachments = Json::array();
        for (const auto& part : parts) {
            if (!part.attachment) continue;
            attachments.push_back({{"part", part.section},
                                   {"filename", part.filename.empty() ? "attachment" : part.filename},
                                   {"size", part.size}, {"content_type", part.mediaType}});
        }
        FetchRecord record;
        record.uid = uid;
        record.literal = headerRaw;
        auto item = itemJson(makeMailItem(record));
        item["text"] = body.text;
        item["html"] = body.html;
        item["attachments"] = std::move(attachments);
        item["load_remote_images"] = scoped.loadRemoteImages;
        item["high_fidelity"] = scoped.highFidelity;
        item["images"] = Json::array();
        for (const auto& image : body.images)
            item["images"].push_back({{"content_id", image.contentId}, {"location", image.location}, {"data_url", image.dataUrl}});
        return item;
    }
    struct Attachment {
        std::string filename, contentType, data;
    };
    Attachment attachment(const std::string& section, const std::string& mailbox, std::uint64_t uid, const std::string& partId) const {
        auto state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto cfg = state->configSnapshot();
        if (!cfg.ready()) throw std::runtime_error(kAccountNotConfigured);
        auto scoped = cfg;
        scoped.mailbox = mailbox.empty() ? cfg.mailbox : mailbox;
        const auto& backend = mailBackend(scoped);
        auto parts = backend.bodyStructure(scoped, uid);
        auto found = std::find_if(parts.begin(), parts.end(), [&](const MimePart& part) {
            return part.attachment && part.section == partId;
        });
        if (found == parts.end()) throw std::runtime_error("Attachment not found; reopen the message");
        auto limit = static_cast<std::uint64_t>(scoped.maxAttachmentMb) * 1024 * 1024;
        if (found->size > limit) throw std::runtime_error("Attachment exceeds max_attachment_mb in config.ini");
        log("INFO", "Downloading attachment " + found->section + " of UID " + std::to_string(uid) + " (" + std::to_string(found->size) + " bytes)");
        Attachment result;
        result.filename = found->filename.empty() ? "attachment" : found->filename;
        static const std::regex safeType(R"(^[a-z0-9][a-z0-9.+-]*/[a-z0-9][a-z0-9.+-]*$)");
        result.contentType = std::regex_match(found->mediaType, safeType) && found->mediaType != "text/html" &&
            found->mediaType != "application/xhtml+xml" && found->mediaType != "image/svg+xml"
            ? found->mediaType : "application/octet-stream";
        result.data = decodeTransferEncoding(backend.attachmentPart(scoped, uid, *found, static_cast<std::size_t>(limit)), found->encoding);
        return result;
    }
    Json setSeen(const std::string& section, const std::string& mailbox, std::uint64_t uid, bool seen) {
        auto state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto cfg = state->configSnapshot();
        if (!cfg.ready()) throw std::runtime_error(kAccountNotConfigured);
        auto target = mailbox.empty() ? cfg.mailbox : mailbox;
        log("INFO", "Marking message UID " + std::to_string(uid) + " as " + (seen ? "read" : "unread") +
            " in " + cfg.section + " / " + target);
        state->setSeen(target, uid, seen);
        return {{"ok", true}, {"uid", std::to_string(uid)}, {"seen", seen}};
    }
    struct RawMessage {
        std::string filename, data;
    };
    RawMessage raw(const std::string& section, const std::string& mailbox, std::uint64_t uid) const {
        auto state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto cfg = state->configSnapshot();
        if (!cfg.ready()) throw std::runtime_error(kAccountNotConfigured);
        auto scoped = cfg;
        scoped.mailbox = mailbox.empty() ? cfg.mailbox : mailbox;
        log("INFO", "Downloading original message UID " + std::to_string(uid) + " from " + scoped.section + " / " + scoped.mailbox);
        auto data = mailBackend(scoped).fullMessage(scoped, uid);
        FetchRecord record;
        record.uid = uid;
        record.literal = data;
        RawMessage result;
        result.filename = emlFilename(makeMailItem(record).subject, uid);
        result.data = std::move(data);
        return result;
    }
};

struct LiveConfig {
    mutable std::mutex mutex;
    AppConfig value;
    explicit LiveConfig(AppConfig config) : value(std::move(config)) {}
    AppConfig snapshot() const {
        std::lock_guard<std::mutex> lock(mutex);
        return value;
    }
    void store(AppConfig next) {
        std::lock_guard<std::mutex> lock(mutex);
        value = std::move(next);
    }
};

inline bool constantTimeEquals(const std::string& a, const std::string& b) {
    unsigned char diff = a.size() == b.size() ? 0 : 1;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i)
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

// Password-protected sessions for optional remote access. Tokens live only in
// memory so restarting the program signs every browser out again.
struct SessionStore {
    enum class Result { Ok, Invalid, Locked };
    std::mutex mutex;
    std::vector<std::string> tokens;
    int failures = 0;
    std::chrono::steady_clock::time_point lockedUntil{};

    static std::string cookieToken(const httplib::Request& request) {
        auto header = request.get_header_value("Cookie");
        std::size_t pos = 0;
        while (pos < header.size()) {
            auto end = header.find(';', pos);
            auto part = trim(header.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
            if (starts(part, "mail_session=")) return part.substr(13);
            if (end == std::string::npos) break;
            pos = end + 1;
        }
        return "";
    }
    bool authorized(const httplib::Request& request) {
        auto token = cookieToken(request);
        if (token.empty()) return false;
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& known : tokens) if (constantTimeEquals(known, token)) return true;
        return false;
    }
    std::string randomToken() const {
        std::random_device device;
        static const char* hex = "0123456789abcdef";
        std::string out;
        for (int i = 0; i < 32; ++i) {
            auto value = static_cast<unsigned>(device()) & 0xffu;
            out += hex[value >> 4];
            out += hex[value & 15];
        }
        return out;
    }
    Result login(const std::string& password, const std::string& expected, std::string& token) {
        std::lock_guard<std::mutex> lock(mutex);
        auto now = std::chrono::steady_clock::now();
        if (now < lockedUntil) return Result::Locked;
        if (password.empty() || expected.empty() || !constantTimeEquals(password, expected)) {
            if (++failures >= 5) { failures = 0; lockedUntil = now + std::chrono::seconds(30); }
            return Result::Invalid;
        }
        failures = 0;
        token = randomToken();
        if (tokens.size() >= 16) tokens.erase(tokens.begin());
        tokens.push_back(token);
        return Result::Ok;
    }
    void logout(const httplib::Request& request) {
        auto token = cookieToken(request);
        std::lock_guard<std::mutex> lock(mutex);
        tokens.erase(std::remove_if(tokens.begin(), tokens.end(), [&](const std::string& known) {
            return constantTimeEquals(known, token);
        }), tokens.end());
    }
    void revokeAll() {
        std::lock_guard<std::mutex> lock(mutex);
        tokens.clear();
    }
};

inline bool remoteHostValid(int port, const std::string& host) {
    // With remote access enabled any LAN address or hostname may be used in
    // Host, but it must carry the configured port to block DNS rebinding.
    std::string name = host;
    if (port != 80) {
        auto expected = ':' + std::to_string(port);
        if (name.size() <= expected.size() || name.compare(name.size() - expected.size(), expected.size(), expected) != 0) return false;
        name.resize(name.size() - expected.size());
    }
    return !name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-:[]") == std::string::npos;
}

inline bool validAccountSection(const std::string& section) {
    return accountSectionName(lower(section));
}

inline bool jsonScalarText(const Json& value, std::string& out) {
    if (value.is_string()) { out = value.get<std::string>(); return true; }
    if (value.is_boolean()) { out = value.get<bool>() ? "true" : "false"; return true; }
    if (value.is_number_integer()) { out = std::to_string(value.get<long long>()); return true; }
    if (value.is_number_unsigned()) { out = std::to_string(value.get<unsigned long long>()); return true; }
    return false;
}

int run(const std::vector<fs::path>& arguments) {
    initializeConsole();
    CurlRuntime curl;
    StopSignals signals;
    auto directory = executableDirectory();
    auto configPath = directory / "config.ini";
    bool noBrowser = false;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        auto arg = arguments[i].u8string();
        if (arg == "--config" && i + 1 < arguments.size()) configPath = fs::absolute(arguments[++i]);
        else if (arg == "--no-browser") noBrowser = true;
        else throw std::runtime_error("Usage: email [--config path] [--no-browser]");
    }
    auto config = loadOrCreateConfig(configPath);
    auto page = readFile(directory / "web" / "index.html");
    auto i18nDir = directory / "web" / "i18n";
    Json i18nManifest = Json::array();
    std::set<std::string> i18nCodes;
    try {
        i18nManifest = Json::parse(readFile(i18nDir / "manifest.json"));
        for (const auto& entry : i18nManifest) {
            if (!entry.is_object() || !entry.contains("code") || !entry["code"].is_string()) continue;
            auto code = entry["code"].get<std::string>();
            if (code.empty() || code.size() > 32) continue;
            bool valid = true;
            for (unsigned char c : code) if (!std::isalnum(c) && c != '-' && c != '_') valid = false;
            if (valid) i18nCodes.insert(std::move(code));
        }
    } catch (const std::exception& e) {
        log("WARN", "Cannot read i18n manifest: " + config.redactAll(e.what()));
    }
    MailService service(config);
    LiveConfig live(config);
    SessionStore sessions;
    std::mutex settingsMutex;
    std::atomic<bool> rebindPending{false};

    // Returns true when the request was rejected and the response is already filled.
    auto rejectRequest = [&](const httplib::Request& request, httplib::Response& response) {
        auto current = live.snapshot();
        auto port = current.httpPort;
        auto host = lower(request.get_header_value("Host"));
        if (current.allowRemote) {
            if (!remoteHostValid(port, host)) {
                respond(response, {{"error", "Invalid Host header"}}, 403);
                return true;
            }
        } else {
            auto suffix = ':' + std::to_string(port);
            auto localhost = "localhost" + suffix;
            auto loopback = "127.0.0.1" + suffix;
            if (host != localhost && host != loopback && !(port == 80 && (host == "localhost" || host == "127.0.0.1"))) {
                respond(response, {{"error", "Localhost access only"}}, 403);
                return true;
            }
        }
        if (request.method == "POST") {
            auto origin = lower(request.get_header_value("Origin"));
            auto originSuffix = port == 80 ? std::string{} : ':' + std::to_string(port);
            bool sameOrigin = origin.empty()
                ? request.get_header_value("Sec-Fetch-Site") != "cross-site"
                : current.allowRemote ? origin == "http://" + host
                                      : origin == "http://localhost" + originSuffix || origin == "http://127.0.0.1" + originSuffix;
            if (!sameOrigin || request.get_header_value("Sec-Fetch-Site") == "cross-site") {
                respond(response, {{"error", "Cross-origin requests are not allowed"}}, 403);
                return true;
            }
        }
        // Only static UI assets, translations, ping and the login endpoints are reachable without a session.
        if (current.allowRemote && starts(request.path, "/api/") && request.path != "/api/login" &&
            request.path != "/api/session" && request.path != "/api/ping" &&
            !starts(request.path, "/api/i18n/") && !sessions.authorized(request)) {
            respond(response, {{"error", "Authentication required"}}, 401);
            return true;
        }
        return false;
    };
    // Wraps a POST handler so host, origin and session checks run after the body is read.
    auto post = [&](auto handler) {
        return [&, handler](const httplib::Request& request, httplib::Response& response) {
            if (rejectRequest(request, response)) return;
            handler(request, response);
        };
    };
    auto defaultSection = [&](const httplib::Request& request) {
        auto section = request.get_param_value("section");
        if (!section.empty()) return section;
        auto current = live.snapshot();
        return current.accounts.empty() ? std::string("imap") : current.accounts.front().section;
    };
    auto applySettingsPayload = [&](const httplib::Request& request, httplib::Response& response) {
        std::lock_guard<std::mutex> guard(settingsMutex);
        auto fail = [&](const std::string& error, int status) {
            respond(response, {{"error", service.redact(error)}}, status);
        };
        auto body = Json::parse(request.body, nullptr, false);
        if (!body.is_object()) { fail("Invalid settings request", 400); return; }
        std::vector<ConfigUpdate> updates;
        auto addField = [&](const std::string& section, const Json& obj, const char* jsonKey, const char* configKey, bool keepEmpty) -> bool {
            if (!obj.contains(jsonKey)) return true;
            std::string text;
            if (!jsonScalarText(obj[jsonKey], text)) return false;
            if (text.find_first_of("\r\n") != std::string::npos || text.find('\0') != std::string::npos) return false;
            text = trim(text);
            if (keepEmpty && text.empty()) return true;
            updates.push_back({section, configKey, std::move(text)});
            return true;
        };
        if (body.contains("http")) {
            const auto& http = body["http"];
            if (!http.is_object()) { fail("Invalid http settings", 400); return; }
            if (!addField("http", http, "port", "port", false) ||
                !addField("http", http, "allow_remote", "allow_remote", false) ||
                !addField("http", http, "access_password", "access_password", true) ||
                !addField("http", http, "bind", "bind", false) ||
                !addField("http", http, "open_browser", "open_browser", false)) {
                fail("Invalid http setting value", 400);
                return;
            }
        }
        if (body.contains("accounts")) {
            const auto& accounts = body["accounts"];
            if (!accounts.is_array()) { fail("Invalid account settings", 400); return; }
            std::set<std::string> seen;
            for (const auto& item : accounts) {
                if (!item.is_object() || !item.contains("section") || !item["section"].is_string()) {
                    fail("Invalid account settings", 400);
                    return;
                }
                auto section = trim(item["section"].get<std::string>());
                if (!validAccountSection(section)) { fail("Invalid account section: " + section, 400); return; }
                if (!seen.insert(lower(section)).second) { fail("Duplicate account section: " + section, 400); return; }
                bool ok = addField(section, item, "protocol", "protocol", false);
                ok = ok && addField(section, item, "server", "server", false);
                ok = ok && addField(section, item, "port", "port", false);
                if (item.contains("account")) ok = ok && addField(section, item, "account", "username", false);
                else ok = ok && addField(section, item, "username", "username", false);
                ok = ok && addField(section, item, "password", "password", true);
                ok = ok && addField(section, item, "security", "security", false);
                ok = ok && addField(section, item, "proxy", "proxy", false);
                ok = ok && addField(section, item, "mailbox", "mailbox", false);
                ok = ok && addField(section, item, "refresh_interval", "refresh_interval", false);
                ok = ok && addField(section, item, "max_message_mb", "max_message_mb", false);
                ok = ok && addField(section, item, "max_attachment_mb", "max_attachment_mb", false);
                ok = ok && addField(section, item, "timeout", "timeout", false);
                ok = ok && addField(section, item, "load_remote_images", "load_remote_images", false);
                ok = ok && addField(section, item, "high_fidelity", "high_fidelity", false);
                ok = ok && addField(section, item, "idle", "idle", false);
                if (!ok) { fail("Invalid value for " + section, 400); return; }
            }
        }
        std::string original;
        try { original = readFile(configPath); }
        catch (const std::exception&) { original = defaultConfigText(); }
        auto patched = patchConfigText(original, updates);
        AppConfig next;
        try { next = parseConfigText(patched); }
        catch (const std::exception& e) { fail(e.what(), 400); return; }
        auto previous = live.snapshot();
        bool changed = patched != original;
        if (changed) {
            try { writeConfigText(configPath, patched); }
            catch (const std::exception& e) { fail(e.what(), 500); return; }
        }
        std::string oldBind = previous.allowRemote ? previous.bindAddress : std::string("127.0.0.1");
        std::string newBind = next.allowRemote ? next.bindAddress : std::string("127.0.0.1");
        bool listenChanged = oldBind != newBind || previous.httpPort != next.httpPort;
        bool passwordChanged = previous.accessPassword != next.accessPassword;
        live.store(next);
        service.apply(next);
        if (passwordChanged) sessions.revokeAll();
        if (listenChanged) rebindPending.store(true);
        log("INFO", changed ? "Settings saved to " + configPath.u8string() : "Settings saved (no changes)");
        respond(response, {{"ok", true}, {"listen_changed", listenChanged}, {"port", next.httpPort}, {"settings", service.settings()}});
    };
    auto configureServer = [&](httplib::Server& server) {
        server.new_task_queue = [] { return new httplib::ThreadPool(4); };
        server.set_read_timeout(5, 0);
        server.set_write_timeout(10, 0);
        server.set_payload_max_length(64 * 1024);
        server.set_default_headers({
            {"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"},
            {"Referrer-Policy", "no-referrer"}, {"X-Frame-Options", "DENY"},
            {"Content-Security-Policy", "default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src data: http: https:; connect-src 'self'; frame-src 'self'; object-src 'none'; base-uri 'none'; form-action 'none'"}
        });
        server.set_pre_routing_handler([&](const httplib::Request& request, httplib::Response& response) {
            // Rejecting before the body is read leaves unread bytes in the socket on POST
            // requests, which makes the server reset the connection instead of replying.
            // POST handlers run the same checks after httplib has drained the request body.
            if (request.method == "POST") return httplib::Server::HandlerResponse::Unhandled;
            return rejectRequest(request, response) ? httplib::Server::HandlerResponse::Handled
                                                    : httplib::Server::HandlerResponse::Unhandled;
        });
        server.Get("/", [&](const httplib::Request&, httplib::Response& response) {
            response.set_content(page, "text/html; charset=utf-8");
        });
        server.Get("/favicon.ico", [](const httplib::Request&, httplib::Response& response) { response.status = 204; });
        // Tiny image used by the page to wait for a newly bound port after saving HTTP settings.
        server.Get("/api/ping", [](const httplib::Request&, httplib::Response& response) {
            static const char gif[] = "GIF89a\x01\x00\x01\x00\x80\x00\x00\x00\x00\x00\xff\xff\xff!\xf9\x04\x01\x00\x00\x00\x00\x2c\x00\x00\x00\x00\x01\x00\x01\x00\x00\x02\x02\x44\x01\x00\x3b";
            response.set_content(std::string(gif, sizeof(gif) - 1), "image/gif");
        });
        server.Get("/api/session", [&](const httplib::Request& request, httplib::Response& response) {
            auto current = live.snapshot();
            respond(response, {{"auth_required", current.allowRemote}, {"authenticated", !current.allowRemote || sessions.authorized(request)}});
        });
        server.Post("/api/login", post([&](const httplib::Request& request, httplib::Response& response) {
            auto current = live.snapshot();
            if (!current.allowRemote) { respond(response, {{"ok", true}}); return; }
            std::string password;
            auto body = Json::parse(request.body, nullptr, false);
            if (body.is_object() && body.contains("password") && body["password"].is_string()) password = body["password"].get<std::string>();
            std::string token;
            auto result = sessions.login(password, current.accessPassword, token);
            if (result == SessionStore::Result::Locked) { respond(response, {{"error", "Too many attempts"}}, 429); return; }
            if (result != SessionStore::Result::Ok) {
                log("WARN", "Rejected remote access login attempt");
                respond(response, {{"error", "Invalid password"}}, 401);
                return;
            }
            log("INFO", "Remote access login succeeded");
            response.set_header("Set-Cookie", "mail_session=" + token + "; Path=/; HttpOnly; SameSite=Strict");
            respond(response, {{"ok", true}});
        }));
        server.Post("/api/logout", post([&](const httplib::Request& request, httplib::Response& response) {
            sessions.logout(request);
            response.set_header("Set-Cookie", "mail_session=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0");
            respond(response, {{"ok", true}});
        }));
        server.Get("/api/i18n/manifest", [&](const httplib::Request&, httplib::Response& response) { respond(response, i18nManifest); });
        server.Get(R"(/api/i18n/([A-Za-z0-9_-]+))", [&](const httplib::Request& request, httplib::Response& response) {
            auto code = request.matches[1].str();
            try {
                if (!i18nCodes.count(code)) { respond(response, {{"error", "Unknown language"}}, 404); return; }
                respond(response, Json::parse(readFile(i18nDir / (code + ".json"))));
            } catch (const std::exception& e) {
                log("ERROR", "Cannot read i18n pack " + code + ": " + service.redact(e.what()));
                respond(response, {{"error", "Cannot read language pack"}}, 500);
            }
        });
        server.Get("/api/settings", [&](const httplib::Request&, httplib::Response& response) {
            try { respond(response, service.settings()); }
            catch (const std::exception& e) { respond(response, {{"error", service.redact(e.what())}}, 500); }
        });
        server.Post("/api/settings", post([&](const httplib::Request& request, httplib::Response& response) {
            applySettingsPayload(request, response);
        }));
        server.Get("/api/folders", [&](const httplib::Request& request, httplib::Response& response) {
            try { respond(response, service.folders(defaultSection(request), request.get_param_value("refresh") == "1")); }
            catch (const std::exception& e) { respond(response, {{"error", service.redact(e.what())}}, 404); }
        });
        server.Get("/api/messages", [&](const httplib::Request& request, httplib::Response& response) {
            try {
                std::uint64_t beforeUid = 0;
                auto beforeText = request.get_param_value("before_uid");
                if (!beforeText.empty()) {
                    if (beforeText.size() > 10 || beforeText.find_first_not_of("0123456789") != std::string::npos)
                        { respond(response, {{"error", "Invalid before_uid"}}, 400); return; }
                    try { beforeUid = std::stoull(beforeText); } catch (...) { beforeUid = 0; }
                    if (!beforeUid || beforeUid > 0xffffffffULL)
                        { respond(response, {{"error", "Invalid before_uid"}}, 400); return; }
                }
                std::size_t limit = kPageSize;
                auto limitText = request.get_param_value("limit");
                if (!limitText.empty()) {
                    if (limitText.size() > 4 || limitText.find_first_not_of("0123456789") != std::string::npos || limitText == "0")
                        { respond(response, {{"error", "Invalid page limit"}}, 400); return; }
                    limit = std::min<std::size_t>(static_cast<std::size_t>(std::stoul(limitText)), kMaxPageLimit);
                }
                respond(response, service.snapshot(defaultSection(request), request.get_param_value("mailbox"),
                                                   request.get_param_value("q"), beforeUid, limit));
            } catch (const std::exception& e) {
                auto error = service.redact(e.what());
                respond(response, {{"error", error}}, error == "Unknown account section" ? 404 : 502);
            }
        });
        server.Get("/api/notifications", [&](const httplib::Request&, httplib::Response& response) {
            try { respond(response, service.notifications()); }
            catch (const std::exception& e) { respond(response, {{"error", service.redact(e.what())}}, 502); }
        });
        server.Get(R"(/api/message/([0-9]{1,10}))", [&](const httplib::Request& request, httplib::Response& response) {
            try {
                auto uid = std::stoull(request.matches[1].str());
                if (!uid || uid > 0xffffffffULL) { respond(response, {{"error", "Invalid message UID"}}, 400); return; }
                respond(response, service.message(defaultSection(request), request.get_param_value("mailbox"), uid));
            } catch (const std::exception& e) {
                auto error = service.redact(e.what());
                log("ERROR", error);
                respond(response, {{"error", error}}, 502);
            }
        });
        server.Get(R"(/api/attachment/([0-9]{1,10})/([0-9]+(?:\.[0-9]+)*))", [&](const httplib::Request& request, httplib::Response& response) {
            try {
                auto uid = std::stoull(request.matches[1].str());
                if (!uid || uid > 0xffffffffULL) { respond(response, {{"error", "Invalid message UID"}}, 400); return; }
                auto file = service.attachment(defaultSection(request), request.get_param_value("mailbox"), uid, request.matches[2].str());
                response.set_header("Content-Disposition", downloadDisposition(file.filename, "attachment"));
                response.set_content(file.data, file.contentType);
            } catch (const std::exception& e) {
                auto error = service.redact(e.what());
                log("ERROR", error);
                respond(response, {{"error", error}}, 502);
            }
        });
        server.Get(R"(/api/raw/([0-9]{1,10}))", [&](const httplib::Request& request, httplib::Response& response) {
            try {
                auto uid = std::stoull(request.matches[1].str());
                if (!uid || uid > 0xffffffffULL) { respond(response, {{"error", "Invalid message UID"}}, 400); return; }
                auto file = service.raw(defaultSection(request), request.get_param_value("mailbox"), uid);
                response.set_header("Content-Disposition", downloadDisposition(file.filename, "message-" + std::to_string(uid) + ".eml"));
                response.set_content(file.data, "message/rfc822");
            } catch (const std::exception& e) {
                auto error = service.redact(e.what());
                log("ERROR", error);
                respond(response, {{"error", error}}, 502);
            }
        });
        server.Post(R"(/api/message/([0-9]{1,10})/seen)", post([&](const httplib::Request& request, httplib::Response& response) {
            auto uid = std::stoull(request.matches[1].str());
            if (!uid || uid > 0xffffffffULL) { respond(response, {{"error", "Invalid message UID"}}, 400); return; }
            auto body = Json::parse(request.body, nullptr, false);
            if (!body.is_object() || !body.contains("seen") || !body["seen"].is_boolean()) {
                respond(response, {{"error", "Invalid read state"}}, 400);
                return;
            }
            auto section = defaultSection(request);
            if (!service.has(section)) { respond(response, {{"error", "Unknown account section"}}, 404); return; }
            try {
                respond(response, service.setSeen(section, request.get_param_value("mailbox"), uid, body["seen"].get<bool>()));
            } catch (const UnsupportedOperation& e) {
                respond(response, {{"error", service.redact(e.what())}}, 400);
                return;
            } catch (const std::exception& e) {
                auto error = service.redact(e.what());
                if (error == kAccountNotConfigured) { respond(response, {{"error", error}}, 503); return; }
                log("ERROR", error);
                respond(response, {{"error", error}}, 502);
            }
        }));
        server.Post("/api/refresh", post([&](const httplib::Request& request, httplib::Response& response) {
            auto section = request.get_param_value("section");
            try {
                if (service.requestRefresh(section, request.get_param_value("mailbox"))) respond(response, {{"ok", true}}, 202);
                else respond(response, {{"error", kAccountNotConfigured}}, 503);
            } catch (const std::exception& e) { respond(response, {{"error", service.redact(e.what())}}, 404); }
        }));
        server.set_error_handler([](const httplib::Request&, httplib::Response& response) {
            if (response.body.empty()) respond(response, {{"error", "Request failed or resource not found"}}, response.status);
        });
        server.set_exception_handler([](const httplib::Request&, httplib::Response& response, std::exception_ptr) {
            respond(response, {{"error", "Internal server error; check the console"}}, 500);
        });
        server.set_logger([](const httplib::Request& request, const httplib::Response& response) {
            if (!starts(request.path, "/api/messages") && !starts(request.path, "/api/notifications") &&
                request.path != "/favicon.ico" && request.path != "/api/ping")
                log("HTTP", request.method + ' ' + request.path + " -> " + std::to_string(response.status));
        });
    };
    auto logListening = [](const AppConfig& current, const std::string& bindHost) {
        if (current.allowRemote) {
            log("INFO", "Server: http://" + bindHost + ':' + std::to_string(current.httpPort) + " (remote access enabled, password required)");
            log("INFO", "Open http://<this computer's IP>:" + std::to_string(current.httpPort) + " from other devices on the network; traffic is plain HTTP, use only on trusted networks.");
        } else {
            log("INFO", "Server: http://localhost:" + std::to_string(current.httpPort));
            log("INFO", "Also available at http://127.0.0.1:" + std::to_string(current.httpPort));
        }
    };
    log("INFO", "Config: " + configPath.u8string());
    log("INFO", "Configured accounts: " + std::to_string(config.accounts.size()) +
        "; minimum refresh interval: " + (config.accounts.empty() ? "30" : std::to_string(config.accounts.front().refreshSeconds)) +
        " s; press Ctrl+C to stop.");
    if (!config.anyReady()) log("INFO", "Mailbox not configured. Fill in the account server, username and password in the settings view or config.ini.");
    service.start();
    if (config.openBrowser && !noBrowser && !openBrowser("http://localhost:" + std::to_string(config.httpPort)))
        log("INFO", "Open the server address in your browser to read mail.");

    bool ok = true;
    bool firstBind = true;
    int rollbackTries = 0;
    struct BoundListen { int port = 0; bool allowRemote = false; std::string bindAddress; };
    BoundListen lastBound;
    while (true) {
        auto current = live.snapshot();
        std::string bindHost = current.allowRemote ? current.bindAddress : std::string("127.0.0.1");
        auto server = std::make_unique<httplib::Server>();
        configureServer(*server);
        rebindPending.store(false);
        if (!server->bind_to_port(bindHost, current.httpPort)) {
            if (firstBind) {
                if (current.allowRemote)
                    throw std::runtime_error("Cannot listen on " + bindHost + ':' + std::to_string(current.httpPort) + "; the address or port may be in use. Change [http] bind or port in config.ini.");
                throw std::runtime_error("Cannot listen on localhost:" + std::to_string(current.httpPort) + "; the port may be in use. Change [http] port in config.ini.");
            }
            if (++rollbackTries > 1)
                throw std::runtime_error("Cannot listen on " + bindHost + ':' + std::to_string(current.httpPort) + " after saving settings");
            log("ERROR", "Cannot listen on " + bindHost + ':' + std::to_string(current.httpPort) + "; reverting to the previous listening address");
            try {
                auto text = readFile(configPath);
                std::vector<ConfigUpdate> revert = {
                    {"http", "port", std::to_string(lastBound.port)},
                    {"http", "allow_remote", lastBound.allowRemote ? "true" : "false"},
                    {"http", "bind", lastBound.bindAddress}
                };
                text = patchConfigText(text, revert);
                writeConfigText(configPath, text);
                auto reverted = parseConfigText(text);
                live.store(reverted);
                service.apply(reverted);
            } catch (const std::exception& e) {
                throw std::runtime_error(std::string("Cannot restore the previous listening address: ") + e.what());
            }
            continue;
        }
        firstBind = false;
        rollbackTries = 0;
        lastBound = {current.httpPort, current.allowRemote, current.bindAddress};
        logListening(current, bindHost);
        std::atomic<bool> stopWatching{false};
        std::atomic<int> reason{0};
        // Signal handlers only set a flag; stop the server outside the signal context.
        std::thread watcher([&] {
            while (!stopWatching.load()) {
                if (signals.requested() && reason.load() == 0) {
                    reason.store(1);
                    server->stop();
                    break;
                }
                if (rebindPending.exchange(false) && reason.load() == 0) {
                    reason.store(2);
                    // Give the settings response a moment to flush before stopping the listener.
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                    server->stop();
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
            }
        });
        try {
            ok = server->listen_after_bind();
        } catch (...) {
            stopWatching.store(true);
            if (server->is_running()) server->stop();
            watcher.join();
            throw;
        }
        stopWatching.store(true);
        if (server->is_running()) server->stop();
        watcher.join();
        server.reset();
        if (reason.load() == 1 || signals.requested()) break;
        if (reason.load() == 2) {
            log("INFO", "Rebinding HTTP server with updated settings...");
            continue;
        }
        break;
    }
    log("INFO", "Stopping server...");
    service.stop();
    return ok ? 0 : 1;

}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        std::vector<mailapp::fs::path> arguments;
        for (int i = 0; i < argc; ++i) arguments.emplace_back(argv[i]);
        return mailapp::run(arguments);
    }
    catch (const std::exception& error) { mailapp::log("ERROR", error.what()); return 1; }
}
