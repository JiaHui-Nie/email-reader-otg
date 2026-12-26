#include <cctype>
#include <set>
#include "imap.hpp"
#include "platform.hpp"
#include "../third_party/httplib.h"
#include "../third_party/json.hpp"

namespace mailapp {
using Json = nlohmann::json;

inline Json itemJson(const MailItem& item) {
    return {{"uid", std::to_string(item.uid)}, {"subject", item.subject}, {"from", item.from},
            {"to", item.to}, {"date", item.date}, {"seen", item.seen}, {"size", item.size}};
}
inline void respond(httplib::Response& response, const Json& value, int status = 200) {
    response.status = status;
    response.set_content(value.dump(-1, ' ', false, Json::error_handler_t::replace), "application/json; charset=utf-8");
}

class MailService {
    const Config config_;
    mutable std::mutex mutex_;
    std::mutex refreshMutex_;
    std::thread starter_;
    Inbox inbox_;
    bool refreshing_ = false;
    std::chrono::steady_clock::time_point lastRefresh_{};
    std::string error_, lastSuccess_;

    void performRefresh(bool force) {
        std::lock_guard<std::mutex> serialize(refreshMutex_);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!force && std::chrono::steady_clock::now() - lastRefresh_ < std::chrono::seconds(config_.refreshSeconds)) return;
            refreshing_ = true;
        }
        auto began = std::chrono::steady_clock::now();
        Inbox fresh;
        std::string error;
        try {
            log("INFO", "Refreshing IMAP inbox at " + config_.server + ':' + std::to_string(config_.imapPort));
            fresh = fetchInbox(config_);
            auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
            log("INFO", "Inbox refreshed: " + std::to_string(fresh.items.size()) + '/' + std::to_string(fresh.total) + " messages (" + std::to_string(elapsed) + " ms)");
        } catch (const std::exception& e) {
            error = redact(redact(e.what(), config_.password), config_.proxy);
            log("ERROR", error);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            refreshing_ = false;
            error_ = std::move(error);
            if (error_.empty()) { inbox_ = std::move(fresh); lastSuccess_ = timestamp(); }
            // Both success and failure count as a refresh so a slow or broken
            // server is not hammered on every 2-second page poll.
            lastRefresh_ = std::chrono::steady_clock::now();
        }
    }
public:
    explicit MailService(Config config) : config_(std::move(config)) {
        if (!config_.ready()) error_ = "Fill in imap.server, imap.username and imap.password in config.ini, then restart the application.";
    }
    ~MailService() { stop(); }
    void start() {
        if (!config_.ready()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            refreshing_ = true;
            lastRefresh_ = std::chrono::steady_clock::now();
        }
        starter_ = std::thread([this] { performRefresh(true); });
    }
    void stop() { if (starter_.joinable()) starter_.join(); }
    bool requestRefresh() {
        if (!config_.ready()) return false;
        performRefresh(true);
        return true;
    }
    // Called only by GET /api/messages: refresh when the elapsed time since
    // the last refresh reaches refresh_interval, otherwise return the cache.
    Json snapshot() {
        if (config_.ready()) performRefresh(false);
        std::lock_guard<std::mutex> lock(mutex_);
        auto items = Json::array();
        for (const auto& item : inbox_.items) items.push_back(itemJson(item));
        return {{"configured", config_.ready()}, {"account", config_.username}, {"mailbox", config_.mailbox},
                {"refresh_interval", config_.refreshSeconds}, {"max_messages", config_.maxMessages},
                {"refreshing", refreshing_}, {"last_success", lastSuccess_}, {"error", error_},
                {"total", inbox_.total}, {"messages", std::move(items)}};
    }
    Json message(std::uint64_t uid) const {
        if (!config_.ready()) throw std::runtime_error("Configure the IMAP account first");
        log("INFO", "Reading message UID " + std::to_string(uid));
        auto raw = fetchMessage(config_, uid);
        FetchRecord record;
        record.uid = uid; record.literal = raw;
        auto item = itemJson(makeMailItem(record));
        MessageBody body;
        extractMime(raw, body);
        item["text"] = body.text;
        item["html"] = body.html;
        item["attachments"] = body.attachments;
        item["images"] = Json::array();
        for (const auto& image : body.images)
            item["images"].push_back({{"content_id", image.contentId}, {"location", image.location}, {"data_url", image.dataUrl}});
        return item;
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
        log("WARN", "Cannot read i18n manifest: " + redact(redact(e.what(), config.password), config.proxy));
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
            log("ERROR", "Cannot read i18n pack " + code + ": " + redact(redact(e.what(), config.password), config.proxy));
            respond(response, {{"error", "Cannot read language pack"}}, 500);
        }
    });
    server.Get("/api/messages", [&](const httplib::Request&, httplib::Response& response) { respond(response, service.snapshot()); });
    server.Get(R"(/api/message/([0-9]{1,10}))", [&](const httplib::Request& request, httplib::Response& response) {
        try {
            auto uid = std::stoull(request.matches[1].str());
            if (!uid || uid > 0xffffffffULL) { respond(response, {{"error", "Invalid message UID"}}, 400); return; }
            respond(response, service.message(uid));
        } catch (const std::exception& e) {
            auto error = redact(redact(e.what(), config.password), config.proxy);
            log("ERROR", error);
            respond(response, {{"error", error}}, 502);
        }
    });
    server.Post("/api/refresh", [&](const httplib::Request&, httplib::Response& response) {
        if (service.requestRefresh()) respond(response, {{"ok", true}}, 202);
        else respond(response, {{"error", "Fill in config.ini and restart the application"}}, 503);
    });
    server.set_error_handler([](const httplib::Request&, httplib::Response& response) {
        if (response.body.empty()) respond(response, {{"error", "Request failed or resource not found"}}, response.status);
    });
    server.set_exception_handler([](const httplib::Request&, httplib::Response& response, std::exception_ptr) {
        respond(response, {{"error", "Internal server error; check the console"}}, 500);
    });
    server.set_logger([](const httplib::Request& request, const httplib::Response& response) {
        if (request.path != "/api/messages" && request.path != "/favicon.ico")
            log("HTTP", request.method + ' ' + request.path + " -> " + std::to_string(response.status));
    });
    if (!server.bind_to_port("127.0.0.1", config.httpPort))
        throw std::runtime_error("Cannot listen on localhost:" + std::to_string(config.httpPort) + "; the port may be in use. Change [http] port in config.ini.");
    log("INFO", "Config: " + configPath.u8string());
    log("INFO", "Server: http://localhost:" + std::to_string(config.httpPort));
    log("INFO", "Also available at http://127.0.0.1:" + std::to_string(config.httpPort));
    log("INFO", "Minimum refresh interval: " + std::to_string(config.refreshSeconds) + " s; press Ctrl+C to stop.");
    if (!config.ready()) log("INFO", "Mailbox not configured. Fill in [imap] server, username and password, then restart.");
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
