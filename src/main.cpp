#include <cctype>
#include <set>
#include "imap.hpp"
#include "idle.hpp"
#include "platform.hpp"
#include "../third_party/httplib.h"
#include "../third_party/json.hpp"

namespace mailapp {
using Json = nlohmann::json;

inline Json itemJson(const MailItem& item) {
    return {{"uid", std::to_string(item.uid)}, {"subject", item.subject}, {"from", item.from},
            {"to", item.to}, {"date", item.date}, {"seen", item.seen}, {"size", item.size}};
}
inline Json accountJson(const Config& c) {
    return {{"section", c.section}, {"name", c.name}, {"account", c.username},
            {"mailbox", c.mailbox}, {"server", c.server}, {"port", c.imapPort},
            {"security", c.security}, {"proxy", c.proxy},
            {"refresh_interval", c.refreshSeconds}, {"max_messages", c.maxMessages},
            {"max_message_mb", c.maxMessageMb}, {"max_attachment_mb", c.maxAttachmentMb}, {"timeout", c.timeoutSeconds},
            {"load_remote_images", c.loadRemoteImages}, {"idle", c.idle},
            {"high_fidelity", c.highFidelity}, {"ready", c.ready()}};
}
inline void respond(httplib::Response& response, const Json& value, int status = 200) {
    response.status = status;
    response.set_content(value.dump(-1, ' ', false, Json::error_handler_t::replace), "application/json; charset=utf-8");
}

struct MailboxCache {
    std::mutex mutex;
    std::mutex refreshMutex, searchMutex;
    Inbox inbox, searchInbox;
    bool refreshing = false, searchValid = false;
    std::atomic<bool> stale{false};
    std::chrono::steady_clock::time_point lastRefresh{}, searchStamp{};
    std::string error, lastSuccess, searchQuery, searchError;
};

struct AccountState {
    const AppConfig* app = nullptr;
    Config config;
    std::mutex cachesMutex;
    std::map<std::string, std::unique_ptr<MailboxCache>> caches;
    std::mutex foldersMutex;
    Json foldersCache = Json::array();
    std::chrono::steady_clock::time_point foldersStamp{};
    std::thread starter;
    std::unique_ptr<IdleWatcher> watcher;

    explicit AccountState(const AppConfig& owner, Config c) : app(&owner), config(std::move(c)) {
        cacheFor(config.mailbox);
    }
    ~AccountState() { stop(); }
    AccountState(const AccountState&) = delete;
    AccountState& operator=(const AccountState&) = delete;

    MailboxCache* cacheFor(const std::string& mailbox) {
        auto key = lower(mailbox);
        std::lock_guard<std::mutex> lock(cachesMutex);
        auto& slot = caches[key];
        if (!slot) slot = std::make_unique<MailboxCache>();
        return slot.get();
    }
    Config scopedConfig(const std::string& mailbox) const {
        Config copy = config;
        copy.mailbox = mailbox;
        return copy;
    }

    void performRefresh(const std::string& mailbox, bool force) {
        auto* cache = cacheFor(mailbox);
        auto scoped = scopedConfig(mailbox);
        std::lock_guard<std::mutex> serialize(cache->refreshMutex);
        auto stale = cache->stale.exchange(false);
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            // An IMAP IDLE push marks the mailbox stale and refreshes at once,
            // even when the configured interval has not elapsed yet.
            if (!force && !stale && std::chrono::steady_clock::now() - cache->lastRefresh < std::chrono::seconds(config.refreshSeconds)) return;
            cache->refreshing = true;
        }
        auto began = std::chrono::steady_clock::now();
        Inbox fresh;
        std::string failure;
        try {
            log("INFO", "Refreshing " + config.section + " / " + mailbox + " at " + config.server + ':' + std::to_string(config.imapPort));
            fresh = fetchInbox(scoped);
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
            log("INFO", config.section + " / " + mailbox + " refreshed: " + std::to_string(fresh.items.size()) + '/' + std::to_string(fresh.total) + " messages (" + std::to_string(elapsed) + " ms)");
        } catch (const std::exception& e) {
            failure = app->redactAll(e.what());
            log("ERROR", config.section + " / " + mailbox + ": " + failure);
        }
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            cache->refreshing = false;
            cache->error = std::move(failure);
            if (cache->error.empty()) { cache->inbox = std::move(fresh); cache->lastSuccess = timestamp(); }
            // Both success and failure count as a refresh so a slow or broken
            // server is not hammered on every 2-second page poll.
            cache->lastRefresh = std::chrono::steady_clock::now();
        }
    }
    std::pair<Inbox, std::string> search(const std::string& mailbox, const std::string& query) {
        auto* cache = cacheFor(mailbox);
        auto scoped = scopedConfig(mailbox);
        std::lock_guard<std::mutex> serialize(cache->searchMutex);
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            if (cache->searchValid && cache->searchQuery == query && cache->searchStamp >= cache->lastRefresh)
                return {cache->searchInbox, cache->searchError};
        }
        Inbox found;
        std::string failure;
        try {
            found = fetchSearch(scoped, query);
        } catch (const std::exception& e) {
            failure = app->redactAll(e.what());
            log("ERROR", config.section + " / " + mailbox + " search: " + failure);
        }
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            cache->searchInbox = found;
            cache->searchQuery = query;
            cache->searchError = failure;
            cache->searchStamp = std::chrono::steady_clock::now();
            cache->searchValid = true;
        }
        return {std::move(found), std::move(failure)};
    }
    Json folders(bool force) {
        std::lock_guard<std::mutex> lock(foldersMutex);
        if (!force && !foldersCache.empty() &&
            std::chrono::steady_clock::now() - foldersStamp < std::chrono::seconds(60)) return foldersCache;
        auto list = fetchFolders(config);
        Json result = Json::array();
        for (const auto& folder : list) result.push_back({{"name", folder.name}, {"attributes", folder.attributes}});
        foldersCache = std::move(result);
        foldersStamp = std::chrono::steady_clock::now();
        return foldersCache;
    }
    void start() {
        if (!config.ready()) return;
        auto* cache = cacheFor(config.mailbox);
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            cache->refreshing = true;
            cache->lastRefresh = std::chrono::steady_clock::now();
        }
        starter = std::thread([this] { performRefresh(config.mailbox, true); });
        if (config.idle) {
            watcher = std::make_unique<IdleWatcher>(config, [this] { cacheFor(config.mailbox)->stale = true; });
            watcher->start();
        }
    }
    void stop() {
        if (watcher) watcher->stop();
        if (starter.joinable()) starter.join();
    }
};

class MailService {
    AppConfig app_;
    std::vector<std::unique_ptr<AccountState>> states_;

    AccountState* find(const std::string& section) const {
        auto target = lower(section);
        for (const auto& state : states_)
            if (lower(state->config.section) == target) return state.get();
        return nullptr;
    }
public:
    explicit MailService(AppConfig config) : app_(std::move(config)) {
        for (const auto& account : app_.accounts)
            states_.push_back(std::make_unique<AccountState>(app_, account));
    }
    ~MailService() { stop(); }
    void start() { for (const auto& state : states_) state->start(); }
    void stop() { for (const auto& state : states_) state->stop(); }
    bool has(const std::string& section) const { return find(section) != nullptr; }
    bool requestRefresh(const std::string& section, const std::string& mailbox) {
        if (section.empty()) {
            bool any = false;
            for (const auto& state : states_) if (state->config.ready()) {
                state->performRefresh(mailbox.empty() ? state->config.mailbox : mailbox, true);
                any = true;
            }
            return any;
        }
        auto* state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        if (!state->config.ready()) return false;
        state->performRefresh(mailbox.empty() ? state->config.mailbox : mailbox, true);
        return true;
    }
    Json folders(const std::string& section, bool force) {
        auto* state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        return {{"section", state->config.section}, {"folders", state->folders(force)}};
    }
    // Called only by GET /api/messages: refresh when the elapsed time since
    // the last refresh reaches refresh_interval, otherwise return the cache.
    Json snapshot(const std::string& section, const std::string& mailbox, const std::string& query) {
        auto* state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        auto target = mailbox.empty() ? state->config.mailbox : mailbox;
        auto* cache = state->cacheFor(target);
        if (state->config.ready()) state->performRefresh(target, false);
        Inbox view;
        std::string searchError;
        if (!query.empty() && state->config.ready()) {
            auto result = state->search(target, query);
            view = std::move(result.first);
            searchError = std::move(result.second);
        }
        bool refreshing, configured = state->config.ready();
        std::string lastSuccess, error;
        {
            std::lock_guard<std::mutex> lock(cache->mutex);
            if (query.empty()) view = cache->inbox;
            refreshing = cache->refreshing;
            lastSuccess = cache->lastSuccess;
            error = searchError.empty() ? cache->error : searchError;
        }
        auto items = Json::array();
        for (const auto& item : view.items) items.push_back(itemJson(item));
        auto accounts = Json::array();
        for (const auto& account : app_.accounts) accounts.push_back(accountJson(account));
        return {{"configured", configured}, {"account", state->config.username},
                {"section", state->config.section}, {"mailbox", target}, {"query", query},
                {"refresh_interval", state->config.refreshSeconds}, {"max_messages", state->config.maxMessages},
                {"refreshing", refreshing}, {"last_success", lastSuccess}, {"error", error},
                {"total", view.total}, {"messages", std::move(items)}, {"accounts", std::move(accounts)}};
    }
    Json message(const std::string& section, const std::string& mailbox, std::uint64_t uid) const {
        auto* state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        if (!state->config.ready()) throw std::runtime_error("Configure the IMAP account first");
        auto scoped = state->scopedConfig(mailbox.empty() ? state->config.mailbox : mailbox);
        log("INFO", "Reading message UID " + std::to_string(uid) + " from " + scoped.section + " / " + scoped.mailbox);
        auto parts = fetchBodyStructure(scoped, uid);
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
        auto headerRaw = fetchHeaderFields(scoped, uid);
        auto literals = fetchPartLiterals(scoped, uid, sections, static_cast<std::size_t>(bodyLimit));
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
        auto* state = find(section);
        if (!state) throw std::runtime_error("Unknown account section");
        if (!state->config.ready()) throw std::runtime_error("Configure the IMAP account first");
        auto scoped = state->scopedConfig(mailbox.empty() ? state->config.mailbox : mailbox);
        auto parts = fetchBodyStructure(scoped, uid);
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
        result.data = decodeTransferEncoding(fetchAttachmentPart(scoped, uid, *found, static_cast<std::size_t>(limit)), found->encoding);
        return result;
    }
};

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
    auto config = loadConfig(configPath);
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
    httplib::Server server;
    server.new_task_queue = [] { return new httplib::ThreadPool(4); };
    server.set_read_timeout(5, 0);
    server.set_write_timeout(10, 0);
    server.set_payload_max_length(1024);
    server.set_default_headers({
        {"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"},
        {"Referrer-Policy", "no-referrer"}, {"X-Frame-Options", "DENY"},
        {"Content-Security-Policy", "default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src data: http: https:; connect-src 'self'; frame-src 'self'; object-src 'none'; base-uri 'none'; form-action 'none'"}
    });
    auto suffix = ':' + std::to_string(config.httpPort);
    auto localhost = "localhost" + suffix;
    auto loopback = "127.0.0.1" + suffix;
    auto originSuffix = config.httpPort == 80 ? std::string{} : suffix;
    server.set_pre_routing_handler([&](const httplib::Request& request, httplib::Response& response) {
        auto host = lower(request.get_header_value("Host"));
        if (host != localhost && host != loopback && !(config.httpPort == 80 && (host == "localhost" || host == "127.0.0.1"))) {
            respond(response, {{"error", "Localhost access only"}}, 403);
            return httplib::Server::HandlerResponse::Handled;
        }
        if (request.method == "POST") {
            auto origin = request.get_header_value("Origin");
            if ((!origin.empty() && origin != "http://localhost" + originSuffix && origin != "http://127.0.0.1" + originSuffix) || request.get_header_value("Sec-Fetch-Site") == "cross-site") {
                respond(response, {{"error", "Cross-origin requests are not allowed"}}, 403);
                return httplib::Server::HandlerResponse::Handled;
            }
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });
    server.Get("/", [&](const httplib::Request&, httplib::Response& response) {
        response.set_content(page, "text/html; charset=utf-8");
    });
    server.Get("/favicon.ico", [](const httplib::Request&, httplib::Response& response) { response.status = 204; });
    server.Get("/api/i18n/manifest", [&](const httplib::Request&, httplib::Response& response) { respond(response, i18nManifest); });
    server.Get(R"(/api/i18n/([A-Za-z0-9_-]+))", [&](const httplib::Request& request, httplib::Response& response) {
        auto code = request.matches[1].str();
        try {
            if (!i18nCodes.count(code)) { respond(response, {{"error", "Unknown language"}}, 404); return; }
            respond(response, Json::parse(readFile(i18nDir / (code + ".json"))));
        } catch (const std::exception& e) {
            log("ERROR", "Cannot read i18n pack " + code + ": " + config.redactAll(e.what()));
            respond(response, {{"error", "Cannot read language pack"}}, 500);
        }
    });
    auto defaultSection = [&](const httplib::Request& request) {
        auto section = request.get_param_value("section");
        return section.empty() ? (config.accounts.empty() ? "imap" : config.accounts.front().section) : section;
    };
    server.Get("/api/folders", [&](const httplib::Request& request, httplib::Response& response) {
        try { respond(response, service.folders(defaultSection(request), request.get_param_value("refresh") == "1")); }
        catch (const std::exception& e) { respond(response, {{"error", e.what()}}, 404); }
    });
    server.Get("/api/messages", [&](const httplib::Request& request, httplib::Response& response) {
        try { respond(response, service.snapshot(defaultSection(request), request.get_param_value("mailbox"), request.get_param_value("q"))); }
        catch (const std::exception& e) { respond(response, {{"error", e.what()}}, 404); }
    });
    server.Get(R"(/api/message/([0-9]{1,10}))", [&](const httplib::Request& request, httplib::Response& response) {
        try {
            auto uid = std::stoull(request.matches[1].str());
            if (!uid || uid > 0xffffffffULL) { respond(response, {{"error", "Invalid message UID"}}, 400); return; }
            respond(response, service.message(defaultSection(request), request.get_param_value("mailbox"), uid));
        } catch (const std::exception& e) {
            auto error = config.redactAll(e.what());
            log("ERROR", error);
            respond(response, {{"error", error}}, 502);
        }
    });
    server.Get(R"(/api/attachment/([0-9]{1,10})/([0-9]+(?:\.[0-9]+)*))", [&](const httplib::Request& request, httplib::Response& response) {
        try {
            auto uid = std::stoull(request.matches[1].str());
            if (!uid || uid > 0xffffffffULL) { respond(response, {{"error", "Invalid message UID"}}, 400); return; }
            auto file = service.attachment(defaultSection(request), request.get_param_value("mailbox"), uid, request.matches[2].str());
            auto ascii = file.filename;
            for (auto& c : ascii) {
                auto byte = static_cast<unsigned char>(c);
                if (byte < 0x20 || byte > 0x7e || c == '"' || c == '\\' || c == ';') c = '_';
            }
            if (ascii.empty()) ascii = "attachment";
            response.set_header("Content-Disposition", "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + urlEncode(file.filename));
            response.set_content(file.data, file.contentType);
        } catch (const std::exception& e) {
            auto error = config.redactAll(e.what());
            log("ERROR", error);
            respond(response, {{"error", error}}, 502);
        }
    });
    server.Post("/api/refresh", [&](const httplib::Request& request, httplib::Response& response) {
        auto section = request.get_param_value("section");
        try {
            if (service.requestRefresh(section, request.get_param_value("mailbox"))) respond(response, {{"ok", true}}, 202);
            else respond(response, {{"error", "Fill in config.ini and restart the application"}}, 503);
        } catch (const std::exception& e) { respond(response, {{"error", e.what()}}, 404); }
    });
    server.set_error_handler([](const httplib::Request&, httplib::Response& response) {
        if (response.body.empty()) respond(response, {{"error", "Request failed or resource not found"}}, response.status);
    });
    server.set_exception_handler([](const httplib::Request&, httplib::Response& response, std::exception_ptr) {
        respond(response, {{"error", "Internal server error; check the console"}}, 500);
    });
    server.set_logger([](const httplib::Request& request, const httplib::Response& response) {
        if (!starts(request.path, "/api/messages") && request.path != "/favicon.ico")
            log("HTTP", request.method + ' ' + request.path + " -> " + std::to_string(response.status));
    });
    if (!server.bind_to_port("127.0.0.1", config.httpPort))
        throw std::runtime_error("Cannot listen on localhost:" + std::to_string(config.httpPort) + "; the port may be in use. Change [http] port in config.ini.");
    log("INFO", "Config: " + configPath.u8string());
    log("INFO", "Server: http://localhost:" + std::to_string(config.httpPort));
    log("INFO", "Also available at http://127.0.0.1:" + std::to_string(config.httpPort));
    log("INFO", "Configured accounts: " + std::to_string(config.accounts.size()) +
        "; minimum refresh interval: " + (config.accounts.empty() ? "30" : std::to_string(config.accounts.front().refreshSeconds)) +
        " s; press Ctrl+C to stop.");
    if (!config.anyReady()) log("INFO", "Mailbox not configured. Fill in [imap] server, username and password, then restart.");
    service.start();
    if (config.openBrowser && !noBrowser && !openBrowser("http://localhost:" + std::to_string(config.httpPort)))
        log("INFO", "Open the server address in your browser to read mail.");
    // Signal handlers only set a flag; stop the server outside the signal context.
    std::atomic<bool> listening{true};
    std::thread stopWatcher([&] {
        while (listening) {
            if (signals.requested() && server.is_running()) { server.stop(); break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
    bool ok = false;
    try { ok = server.listen_after_bind(); }
    catch (...) { listening = false; stopWatcher.join(); throw; }
    listening = false;
    stopWatcher.join();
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
