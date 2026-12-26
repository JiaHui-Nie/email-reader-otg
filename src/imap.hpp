#pragma once
#include "config.hpp"
#include "mime.hpp"
#include <curl/curl.h>
#include <cstdlib>
#include <limits>

namespace mailapp {
class CurlRuntime {
public:
    CurlRuntime() {
        auto status = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (status != CURLE_OK) throw std::runtime_error("Cannot initialize libcurl: " + std::string(curl_easy_strerror(status)));
        auto version = curl_version_info(CURLVERSION_NOW);
        bool imap = false, imaps = false;
        for (auto protocol = version->protocols; protocol && *protocol; ++protocol) {
            if (std::string(*protocol) == "imap") imap = true;
            if (std::string(*protocol) == "imaps") imaps = true;
        }
        if (!imap || !imaps || !(version->features & CURL_VERSION_SSL)) {
            curl_global_cleanup();
            throw std::runtime_error("libcurl must be built with IMAP, IMAPS and TLS support");
        }
    }
    ~CurlRuntime() { curl_global_cleanup(); }
    CurlRuntime(const CurlRuntime&) = delete;
    CurlRuntime& operator=(const CurlRuntime&) = delete;
};
inline std::string urlEncode(const std::string& s) {
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') out << c;
        else out << '%' << std::setw(2) << std::setfill('0') << static_cast<unsigned>(c);
    }
    return out.str();
}
inline std::string environmentValue(const char* name) {
#ifdef _MSC_VER
    char* buffer = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&buffer, &size, name) != 0 || !buffer) return "";
    std::string value(buffer);
    std::free(buffer);
    return value;
#else
    const char* value = std::getenv(name);
    return value ? value : "";
#endif
}
inline std::string noProxyList() {
    // Setting CURLOPT_NOPROXY overrides libcurl's environment handling, so merge
    // no_proxy/NO_PROXY explicitly and keep loopback addresses direct.
    std::string result = "localhost,127.0.0.1,::1,[::1]";
    for (const char* name : {"no_proxy", "NO_PROXY"}) {
        auto value = environmentValue(name);
        if (!value.empty()) {
            result += ',';
            result += value;
        }
    }
    return result;
}

struct ImapResponse {
    std::string data;
    std::size_t limit;
    std::size_t lastHeaderStart = 0, lastHeaderSize = 0;
    bool tooLarge = false, allocationFailed = false;
};
inline std::size_t receiveImapResponse(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& response = *static_cast<ImapResponse*>(context);
    if (size && count > std::numeric_limits<std::size_t>::max() / size) {
        response.tooLarge = true;
        return 0;
    }
    auto bytes = size * count;
    if (bytes > response.limit - response.data.size()) {
        response.tooLarge = true;
        return 0;
    }
    try { response.data.append(data, bytes); }
    catch (...) { response.allocationFailed = true; return 0; }
    return bytes;
}
inline std::size_t receiveImapHeader(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& response = *static_cast<ImapResponse*>(context);
    response.lastHeaderStart = response.data.size();
    auto received = receiveImapResponse(data, size, count, context);
    response.lastHeaderSize = received;
    return received;
}
inline std::size_t receiveImapBody(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& response = *static_cast<ImapResponse*>(context);
    if (size && count > std::numeric_limits<std::size_t>::max() / size) {
        response.tooLarge = true;
        return 0;
    }
    auto bytes = size * count;
    // libcurl echoes a custom-command response line to both callbacks. Newer
    // versions then stream FETCH literals through the body callback instead.
    auto duplicate = response.lastHeaderSize;
    response.lastHeaderSize = 0;
    if (duplicate && bytes >= duplicate && response.data.compare(response.lastHeaderStart, duplicate, data, duplicate) == 0) {
        auto received = receiveImapResponse(data + duplicate, 1, bytes - duplicate, context);
        return received == bytes - duplicate ? bytes : 0;
    }
    return receiveImapResponse(data, size, count, context);
}
inline void validateImapResponse(const std::string& raw, const std::string& password, std::size_t maxBytes) {
    static const std::regex failure(R"(^[^*+ \t]+ (?:NO|BAD)(?: |$))", std::regex::icase);
    static const std::regex literalEnd(R"(\{([0-9]+)\+?\}$)");
    std::size_t pos = 0;
    while (pos < raw.size()) {
        auto end = raw.find('\n', pos);
        if (end == std::string::npos) end = raw.size();
        auto line = raw.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        pos = std::min(raw.size(), end + 1);
        if (std::regex_search(line, failure))
            throw std::runtime_error("IMAP command rejected: " + redact(line, password));
        std::smatch literal;
        if (std::regex_search(line, literal, literalEnd)) {
            auto length = std::stoull(literal[1].str());
            // Older libcurl versions may omit an oversized literal from callbacks.
            // Its declared length still identifies a size-limit failure precisely.
            if (length > maxBytes) throw std::runtime_error("IMAP response exceeds the configured size limit");
            if (length > raw.size() - pos) throw std::runtime_error("Truncated IMAP response");
            pos += static_cast<std::size_t>(length);
        }
    }
}

// Reuse one easy handle per thread so the authenticated IMAP connection stays
// alive across commands; easy handles are not safe to share between threads.
struct ImapConnection {
    CURL* handle = nullptr;
    std::string fingerprint;
    bool broken = false;
    ImapConnection() = default;
    ~ImapConnection() { if (handle) curl_easy_cleanup(handle); }
    ImapConnection(const ImapConnection&) = delete;
    ImapConnection& operator=(const ImapConnection&) = delete;

    static std::string keyFor(const Config& c) {
        return lower(c.section) + '|' + lower(c.server) + ':' + std::to_string(c.imapPort) + '|' + c.username + '|' + c.password
             + '|' + c.mailbox + '|' + lower(c.security) + '|' + lower(c.proxy);
    }
    CURL* acquire(const Config& c) {
        auto key = keyFor(c);
        if (!handle || broken || key != fingerprint) {
            if (handle) curl_easy_cleanup(handle);
            handle = curl_easy_init();
            fingerprint = std::move(key);
            broken = false;
        } else {
            // curl_easy_reset keeps the live connection, TLS session and login state.
            curl_easy_reset(handle);
        }
        if (!handle) throw std::runtime_error("Cannot create libcurl request");
        return handle;
    }
    void detachCallbacks() {
        if (handle) {
            curl_easy_setopt(handle, CURLOPT_HEADERDATA, nullptr);
            curl_easy_setopt(handle, CURLOPT_WRITEDATA, nullptr);
        }
    }
    void drop() { broken = true; }
};
inline ImapConnection& imapConnection() {
    static thread_local ImapConnection connection;
    return connection;
}

inline std::string requestImap(const Config& c, const std::string& command, std::size_t maxBytes) {
    ImapResponse response{{}, maxBytes};
    char error[CURL_ERROR_SIZE]{};
    auto& connection = imapConnection();
    // Any failure can leave unread bytes on the wire; discard the connection
    // before the next command instead of reusing a desynchronized session.
    struct Guard { ImapConnection& connection; bool drop = true; ~Guard() { if (drop) connection.drop(); } } guard{connection};
    CURL* curl = connection.acquire(c);
    auto host = c.server;
    if (host.find(':') != std::string::npos && host.front() != '[') host = '[' + host + ']';
    auto url = std::string(c.security == "ssl" ? "imaps://" : "imap://") + host + ':' + std::to_string(c.imapPort) + '/' + urlEncode(c.mailbox);
    auto option = [&](CURLoption key, auto value) {
        auto status = curl_easy_setopt(curl, key, value);
        if (status != CURLE_OK) throw std::runtime_error("Cannot configure libcurl: " + std::string(curl_easy_strerror(status)));
    };
    option(CURLOPT_URL, url.c_str());
    option(CURLOPT_USERNAME, c.username.c_str());
    option(CURLOPT_PASSWORD, c.password.c_str());
    option(CURLOPT_CUSTOMREQUEST, command.c_str());
    // Empty proxy uses libcurl's standard environment variables; "none" disables proxying.
    if (lower(c.proxy) == "none") option(CURLOPT_PROXY, "");
    else if (!c.proxy.empty()) option(CURLOPT_PROXY, c.proxy.c_str());
    auto noProxy = noProxyList();
    option(CURLOPT_NOPROXY, noProxy.c_str());
    option(CURLOPT_NOSIGNAL, 1L);
    option(CURLOPT_CONNECTTIMEOUT, static_cast<long>(std::min(10, c.timeoutSeconds)));
    option(CURLOPT_TIMEOUT, static_cast<long>(c.timeoutSeconds));
    option(CURLOPT_USE_SSL, static_cast<long>(c.security == "none" ? CURLUSESSL_NONE : CURLUSESSL_ALL));
    option(CURLOPT_SSL_VERIFYPEER, 1L);
    option(CURLOPT_SSL_VERIFYHOST, 2L);
    option(CURLOPT_ERRORBUFFER, error);
    // Collect metadata and binary literals in wire order across libcurl versions.
    option(CURLOPT_HEADERFUNCTION, receiveImapHeader);
    option(CURLOPT_HEADERDATA, &response);
    option(CURLOPT_WRITEFUNCTION, receiveImapBody);
    option(CURLOPT_WRITEDATA, &response);
    auto status = curl_easy_perform(curl);
    // Some libcurl versions leave the tagged FETCH completion buffered when a
    // short literal arrives in one read. A NOOP on the same connection drains
    // that metadata before the response is parsed (UID may follow the literal).
    if (status == CURLE_OK && starts(command, "UID FETCH ")) {
        // libcurl can deliver the FETCH tagged completion and trailing UID
        // during the NOOP perform, so keep appending to the same response but
        // give the drained metadata its own allowance and error buffer.
        char drainError[CURL_ERROR_SIZE]{};
        option(CURLOPT_CUSTOMREQUEST, "NOOP");
        option(CURLOPT_ERRORBUFFER, drainError);
        response.limit = maxBytes + 262144;
        status = curl_easy_perform(curl);
        response.limit = maxBytes;
        if (status != CURLE_OK && drainError[0]) std::copy_n(drainError, CURL_ERROR_SIZE, error);
    }
    connection.detachCallbacks();
    if (response.tooLarge) throw std::runtime_error("IMAP response exceeds the configured size limit");
    if (response.allocationFailed) throw std::runtime_error("Cannot allocate memory for the IMAP response");
    if (status != CURLE_OK) {
        std::string reason;
        switch (status) {
            case CURLE_COULDNT_RESOLVE_HOST: reason = "Cannot resolve IMAP server"; break;
            case CURLE_COULDNT_CONNECT: reason = "Cannot connect to IMAP server/port"; break;
            case CURLE_OPERATION_TIMEDOUT: reason = "IMAP request timed out"; break;
            case CURLE_SSL_CONNECT_ERROR: reason = "TLS handshake failed; check security mode and port"; break;
            case CURLE_PEER_FAILED_VERIFICATION: reason = "TLS certificate verification failed"; break;
            case CURLE_LOGIN_DENIED: reason = "IMAP login failed; check account, app password, and whether IMAP is enabled"; break;
            case CURLE_FILESIZE_EXCEEDED: reason = "IMAP response exceeds the configured size limit"; break;
#if LIBCURL_VERSION_NUM >= 0x080600
            case CURLE_TOO_LARGE: reason = "IMAP response exceeds libcurl's size limit"; break;
#endif
            default: reason = "IMAP request failed (libcurl " + std::to_string(status) + ')';
        }
        throw std::runtime_error(reason + ": " + redact(redact(trim(error[0] ? error : curl_easy_strerror(status)), c.password), c.proxy));
    }
    validateImapResponse(response.data, c.password, maxBytes);
    guard.drop = false;
    return std::move(response.data);
}

struct FetchRecord {
    std::uint64_t uid = 0, size = 0;
    bool seen = false;
    std::string literal;
    bool hasLiteral = false;
};
inline std::vector<FetchRecord> parseFetch(const std::string& raw) {
    static const std::regex fetchStart(R"(^\* [0-9]+ FETCH \()", std::regex::icase);
    static const std::regex literalEnd(R"(\{([0-9]+)\+?\}$)");
    static const std::regex uidPattern(R"((?:^|[ (])UID ([0-9]+)(?:[ )]|$))", std::regex::icase);
    static const std::regex sizePattern(R"(RFC822\.SIZE ([0-9]+))", std::regex::icase);
    static const std::regex flagsPattern(R"(FLAGS \(([^)]*)\))", std::regex::icase);
    std::vector<FetchRecord> records;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        auto lineEnd = raw.find('\n', pos);
        if (lineEnd == std::string::npos) lineEnd = raw.size();
        auto line = raw.substr(pos, lineEnd - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        pos = std::min(raw.size(), lineEnd + 1);
        if (!std::regex_search(line, fetchStart)) continue;
        FetchRecord record;
        std::string metadata;
        while (true) {
            metadata += line + ' ';
            std::smatch literal;
            if (!std::regex_search(line, literal, literalEnd)) break;
            auto length = std::stoull(literal[1].str());
            if (length > raw.size() - pos) throw std::runtime_error("Truncated IMAP FETCH response");
            if (!record.hasLiteral) {
                record.literal = raw.substr(pos, static_cast<std::size_t>(length));
                record.hasLiteral = true;
            }
            pos += static_cast<std::size_t>(length);
            lineEnd = raw.find('\n', pos);
            if (lineEnd == std::string::npos) lineEnd = raw.size();
            line = raw.substr(pos, lineEnd - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            pos = std::min(raw.size(), lineEnd + 1);
        }
        std::smatch match;
        if (std::regex_search(metadata, match, uidPattern)) record.uid = std::stoull(match[1].str());
        if (std::regex_search(metadata, match, sizePattern)) record.size = std::stoull(match[1].str());
        if (std::regex_search(metadata, match, flagsPattern)) record.seen = lower(match[1].str()).find("\\seen") != std::string::npos;
        if (record.uid) records.push_back(std::move(record));
    }
    return records;
}
struct MailItem {
    std::uint64_t uid = 0, size = 0;
    bool seen = false;
    std::string subject, from, to, date;
};
inline MailItem makeMailItem(const FetchRecord& record) {
    auto h = parseHeaders(record.literal);
    MailItem item;
    item.uid = record.uid; item.size = record.size; item.seen = record.seen;
    item.subject = decodeHeader(header(h, "subject"));
    item.from = decodeHeader(header(h, "from"));
    item.to = decodeHeader(header(h, "to"));
    item.date = decodeHeader(header(h, "date"));
    return item;
}
struct Inbox {
    std::vector<MailItem> items;
    std::size_t total = 0;
};
inline std::vector<std::uint64_t> parseSearchIds(const std::string& raw) {
    std::vector<std::uint64_t> ids;
    std::istringstream lines(raw);
    std::string line;
    bool found = false;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!starts(lower(line), "* search")) continue;
        found = true;
        std::istringstream numbers(line.substr(8));
        std::uint64_t uid;
        while (numbers >> uid) if (uid > 0 && uid <= 0xffffffffULL) ids.push_back(uid);
    }
    if (!found) throw std::runtime_error("IMAP server returned an unrecognized SEARCH response");
    std::sort(ids.begin(), ids.end(), std::greater<std::uint64_t>());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}
inline Inbox fetchHeadersForIds(const Config& config, std::vector<std::uint64_t> ids) {
    Inbox inbox;
    inbox.total = ids.size();
    if (ids.empty()) return inbox;
    if (ids.size() > static_cast<std::size_t>(config.maxMessages)) ids.resize(config.maxMessages);
    std::string set;
    for (auto uid : ids) { if (!set.empty()) set += ','; set += std::to_string(uid); }
    auto raw = requestImap(config, "UID FETCH " + set + " (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER.FIELDS (DATE FROM TO SUBJECT)])", 16 * 1024 * 1024);
    for (const auto& record : parseFetch(raw)) if (record.hasLiteral) inbox.items.push_back(makeMailItem(record));
    // UIDs returned by SEARCH can all disappear before FETCH runs; an empty
    // result is a valid inbox state rather than a failed refresh that keeps stale mail.
    std::sort(inbox.items.begin(), inbox.items.end(), [](const MailItem& a, const MailItem& b) { return a.uid > b.uid; });
    return inbox;
}
inline Inbox fetchInbox(const Config& config) {
    return fetchHeadersForIds(config, parseSearchIds(requestImap(config, "UID SEARCH ALL", 32 * 1024 * 1024)));
}
inline std::string imapQuote(const std::string& value) {
    std::string out = "\"";
    for (char c : value) {
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    out += '"';
    return out;
}
inline Inbox fetchSearch(const Config& config, const std::string& query) {
    if (query.empty()) return fetchInbox(config);
    if (query.size() > 100 || query.find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("Search query must be at most 100 characters on one line");
    auto quoted = imapQuote(query);
    auto command = "UID SEARCH CHARSET UTF-8 OR OR OR SUBJECT " + quoted + " FROM " + quoted
                 + " TO " + quoted + " TEXT " + quoted;
    return fetchHeadersForIds(config, parseSearchIds(requestImap(config, command, 32 * 1024 * 1024)));
}
struct FolderInfo {
    std::string name, attributes;
};
inline std::string parseImapAtom(const std::string& raw, std::size_t& pos, const std::string& password) {
    if (pos >= raw.size()) throw std::runtime_error("Truncated IMAP LIST response");
    if (raw[pos] == '"') {
        ++pos;
        std::string out;
        while (pos < raw.size() && raw[pos] != '"') {
            if (raw[pos] == '\\' && pos + 1 < raw.size()) { out += raw[++pos]; ++pos; }
            else out += raw[pos++];
        }
        if (pos >= raw.size()) throw std::runtime_error("Truncated IMAP LIST quoted string");
        ++pos;
        return out;
    }
    if (raw[pos] == '{') {
        auto close = raw.find('}', pos);
        if (close == std::string::npos) throw std::runtime_error("Truncated IMAP LIST literal");
        auto length = std::stoull(raw.substr(pos + 1, close - pos - 1));
        pos = close + 1;
        if (pos < raw.size() && raw[pos] == '\r') ++pos;
        if (pos < raw.size() && raw[pos] == '\n') ++pos;
        if (length > raw.size() - pos) throw std::runtime_error("Truncated IMAP LIST literal");
        auto out = raw.substr(pos, static_cast<std::size_t>(length));
        pos += static_cast<std::size_t>(length);
        return out;
    }
    auto end = raw.find_first_of(" \r\n", pos);
    if (end == std::string::npos) end = raw.size();
    auto out = raw.substr(pos, end - pos);
    pos = end;
    if (out.empty()) throw std::runtime_error("IMAP command rejected: " + redact(raw.substr(pos), password));
    return out;
}
inline std::vector<FolderInfo> fetchFolders(const Config& config) {
    auto raw = requestImap(config, "LIST \"\" \"*\"", 4 * 1024 * 1024);
    std::vector<FolderInfo> folders;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        auto lineEnd = raw.find('\n', pos);
        if (lineEnd == std::string::npos) lineEnd = raw.size();
        auto line = raw.substr(pos, lineEnd - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!starts(lower(line), "* list ")) { pos = std::min(raw.size(), lineEnd + 1); continue; }
        std::size_t cursor = pos + 7;
        auto attributes = parseImapAtom(raw, cursor, config.password);
        while (cursor < raw.size() && (raw[cursor] == ' ' || raw[cursor] == '\t')) ++cursor;
        auto delimiter = parseImapAtom(raw, cursor, config.password);
        (void)delimiter;
        while (cursor < raw.size() && (raw[cursor] == ' ' || raw[cursor] == '\t')) ++cursor;
        auto name = parseImapAtom(raw, cursor, config.password);
        if (!name.empty()) folders.push_back({std::move(name), lower(attributes)});
        auto next = raw.find('\n', cursor);
        pos = next == std::string::npos ? raw.size() : next + 1;
    }
    return folders;
}
inline std::string fetchMessage(const Config& config, std::uint64_t uid) {
    auto id = std::to_string(uid);
    auto sizeRecords = parseFetch(requestImap(config, "UID FETCH " + id + " (UID RFC822.SIZE)", 65536));
    auto found = std::find_if(sizeRecords.begin(), sizeRecords.end(), [&](const FetchRecord& item) { return item.uid == uid; });
    if (found == sizeRecords.end()) throw std::runtime_error("Message no longer exists; refresh the inbox");
    auto limit = static_cast<std::uint64_t>(config.maxMessageMb) * 1024 * 1024;
    if (found->size > limit) throw std::runtime_error("Message exceeds max_message_mb in config.ini");
    auto records = parseFetch(requestImap(config, "UID FETCH " + id + " (UID BODY.PEEK[])", static_cast<std::size_t>(limit + 65536)));
    for (const auto& record : records) if (record.uid == uid && record.hasLiteral) {
        if (record.literal.size() > limit) throw std::runtime_error("Message exceeds max_message_mb in config.ini");
        return record.literal;
    }
    throw std::runtime_error("Message body was not returned; it may have been removed");
}
}
