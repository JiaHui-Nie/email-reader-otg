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
    std::size_t echoStart = 0, echoSize = 0, echoMatched = 0;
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
    auto start = response.data.size();
    auto received = receiveImapResponse(data, size, count, context);
    response.echoStart = start;
    response.echoSize = received;
    response.echoMatched = 0;
    return received;
}
inline std::size_t receiveImapBody(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& response = *static_cast<ImapResponse*>(context);
    if (size && count > std::numeric_limits<std::size_t>::max() / size) {
        response.tooLarge = true;
        return 0;
    }
    auto bytes = size * count;
    if (!bytes) return 0;
    // libcurl echoes a custom-command response line to both callbacks. Older
    // versions may split the echoed line across body chunks; newer versions
    // stream FETCH literals directly to the body callback instead.
    std::size_t skip = 0;
    if (response.echoMatched < response.echoSize) {
        auto remaining = response.echoSize - response.echoMatched;
        auto compare = std::min(remaining, bytes);
        if (response.data.compare(response.echoStart + response.echoMatched, compare, data, compare) == 0) {
            response.echoMatched += compare;
            skip = compare;
        } else {
            response.echoSize = response.echoMatched = 0;
        }
        if (response.echoMatched == response.echoSize) response.echoSize = response.echoMatched = 0;
    }
    if (bytes == skip) return bytes;
    auto received = receiveImapResponse(data + skip, 1, bytes - skip, context);
    return received == bytes - skip ? bytes : 0;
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
    if (status == CURLE_QUOTE_ERROR) {
        // libcurl reports a tagged NO/BAD to a custom command as CURLE_QUOTE_ERROR;
        // surface the server's tagged line when it was captured before falling back.
        validateImapResponse(response.data, c.password, maxBytes);
    }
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
    std::map<std::string, std::string> literals;
    std::string bodyStructure;
};
inline std::string balancedParens(const std::string& text, std::size_t open) {
    if (open >= text.size() || text[open] != '(') return "";
    int depth = 0;
    bool quoted = false;
    std::string out;
    for (std::size_t i = open; i < text.size(); ++i) {
        char c = text[i];
        if (quoted) {
            out += c;
            if (c == '\\' && i + 1 < text.size()) { out += text[++i]; continue; }
            if (c == '"') quoted = false;
            continue;
        }
        if (c == '"') { quoted = true; out += c; continue; }
        if (c == '(') ++depth;
        else if (c == ')') {
            --depth;
            out += c;
            if (depth == 0) return out;
            continue;
        }
        out += c;
    }
    return "";
}
inline std::vector<FetchRecord> parseFetch(const std::string& raw) {
    static const std::regex fetchStart(R"(^\* [0-9]+ FETCH \()", std::regex::icase);
    static const std::regex literalEnd(R"(\{([0-9]+)\+?\}$)");
    static const std::regex uidPattern(R"((?:^|[ (])UID ([0-9]+)(?:[ )]|$))", std::regex::icase);
    static const std::regex sizePattern(R"(RFC822\.SIZE ([0-9]+))", std::regex::icase);
    static const std::regex flagsPattern(R"(FLAGS \(([^)]*)\))", std::regex::icase);
    static const std::regex bodySectionPattern(R"(BODY\[([0-9]+(?:\.[0-9]+)*)\])", std::regex::icase);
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
        std::string metadata, segment;
        while (true) {
            metadata += line + ' ';
            segment += line + ' ';
            std::smatch literal;
            if (!std::regex_search(line, literal, literalEnd)) break;
            auto length = std::stoull(literal[1].str());
            if (length > raw.size() - pos) throw std::runtime_error("Truncated IMAP FETCH response");
            auto value = raw.substr(pos, static_cast<std::size_t>(length));
            // Numeric BODY[section] items are paired with literals in wire order.
            std::string section;
            for (auto it = std::sregex_iterator(segment.begin(), segment.end(), bodySectionPattern); it != std::sregex_iterator(); ++it)
                section = (*it)[1].str();
            if (section.empty() && lower(segment).find("body[header.fields") != std::string::npos) section = "HEADER";
            if (!section.empty()) record.literals[section] = value;
            if (!record.hasLiteral) {
                record.literal = std::move(value);
                record.hasLiteral = true;
            }
            segment.clear();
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
        auto lowerMeta = lower(metadata);
        auto found = lowerMeta.find("bodystructure");
        if (found != std::string::npos) {
            auto open = metadata.find('(', found + 13);
            if (open != std::string::npos) record.bodyStructure = balancedParens(metadata, open);
        }
        // A single-UID FETCH only returns data for the requested message. The
        // UID is accepted in either direction because libcurl may finish a
        // short literal before reading the trailing metadata that follows it.
        if (record.uid || record.hasLiteral) records.push_back(std::move(record));
    }
    return records;
}
struct MailItem {
    std::uint64_t uid = 0, size = 0;
    bool seen = false;
    std::string subject, from, sender, to, date;
};
inline MailItem makeMailItem(const FetchRecord& record) {
    auto h = parseHeaders(record.literal);
    MailItem item;
    item.uid = record.uid; item.size = record.size; item.seen = record.seen;
    item.subject = decodeHeader(header(h, "subject"));
    item.from = decodeHeader(header(h, "from"));
    item.sender = decodeHeader(header(h, "sender"));
    item.to = decodeHeader(header(h, "to"));
    item.date = decodeHeader(header(h, "date"));
    return item;
}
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
// Full UID list (newest first) used for paging; headers are fetched one page at a time.
inline std::vector<std::uint64_t> fetchInboxIds(const Config& config) {
    return parseSearchIds(requestImap(config, "UID SEARCH ALL", 32 * 1024 * 1024));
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
inline std::vector<std::uint64_t> fetchSearchIds(const Config& config, const std::string& query) {
    if (query.size() > 100 || query.find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("Search query must be at most 100 characters on one line");
    auto quoted = imapQuote(query);
    auto command = "UID SEARCH CHARSET UTF-8 OR OR OR SUBJECT " + quoted + " FROM " + quoted
                 + " TO " + quoted + " TEXT " + quoted;
    return parseSearchIds(requestImap(config, command, 32 * 1024 * 1024));
}
// Fetches headers only for the given UIDs (one page or a few missing entries).
// Already fetched headers are kept in the caller's cache, so paging back and
// forth and the regular refresh never redownload the same headers.
inline std::vector<MailItem> fetchHeadersForIds(const Config& config, const std::vector<std::uint64_t>& ids) {
    std::vector<MailItem> items;
    if (ids.empty()) return items;
    std::string set;
    for (auto uid : ids) { if (!set.empty()) set += ','; set += std::to_string(uid); }
    auto raw = requestImap(config, "UID FETCH " + set + " (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER.FIELDS (DATE FROM TO SUBJECT SENDER)])", 16 * 1024 * 1024);
    // A batch FETCH needs the UID to attribute each literal to its message.
    for (const auto& record : parseFetch(raw)) if (record.hasLiteral && record.uid) items.push_back(makeMailItem(record));
    // UIDs returned by SEARCH can all disappear before FETCH runs; a missing
    // entry is skipped by the caller instead of failing the whole page.
    std::sort(items.begin(), items.end(), [](const MailItem& a, const MailItem& b) { return a.uid > b.uid; });
    return items;
}

// ---- BODYSTRUCTURE parsing so reading a message only downloads body and inline image parts ----
struct SExpr {
    bool list = false;
    std::string atom;
    std::vector<SExpr> items;
};
inline void skipSExprSpaces(const std::string& raw, std::size_t& pos) {
    while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\t' || raw[pos] == '\r' || raw[pos] == '\n')) ++pos;
}
inline SExpr parseSExpr(const std::string& raw, std::size_t& pos, int depth = 0) {
    if (depth > 60) throw std::runtime_error("BODYSTRUCTURE nesting is too deep");
    skipSExprSpaces(raw, pos);
    if (pos >= raw.size()) throw std::runtime_error("Truncated BODYSTRUCTURE");
    SExpr node;
    if (raw[pos] == '(') {
        ++pos;
        node.list = true;
        while (true) {
            skipSExprSpaces(raw, pos);
            if (pos >= raw.size()) throw std::runtime_error("Truncated BODYSTRUCTURE");
            if (raw[pos] == ')') { ++pos; return node; }
            node.items.push_back(parseSExpr(raw, pos, depth + 1));
        }
    }
    if (raw[pos] == '"') {
        ++pos;
        while (pos < raw.size() && raw[pos] != '"') {
            if (raw[pos] == '\\' && pos + 1 < raw.size()) { node.atom += raw[++pos]; ++pos; }
            else node.atom += raw[pos++];
        }
        if (pos >= raw.size()) throw std::runtime_error("Truncated BODYSTRUCTURE string");
        ++pos;
        return node;
    }
    auto start = pos;
    while (pos < raw.size() && raw[pos] != ' ' && raw[pos] != '\t' && raw[pos] != '\r' && raw[pos] != '\n' && raw[pos] != '(' && raw[pos] != ')') ++pos;
    auto atom = raw.substr(start, pos - start);
    if (lower(atom) != "nil") node.atom = std::move(atom);
    return node;
}
inline std::string sAtom(const SExpr& node, std::size_t index) {
    return index < node.items.size() && !node.items[index].list ? node.items[index].atom : "";
}
inline std::map<std::string, std::string> sParams(const SExpr& node) {
    std::map<std::string, std::string> result;
    if (!node.list) return result;
    for (std::size_t i = 0; i + 1 < node.items.size(); i += 2) {
        auto key = lower(node.items[i].atom);
        if (!key.empty() && !node.items[i + 1].list) result[key] = node.items[i + 1].atom;
    }
    return result;
}
inline std::string paramString(const std::map<std::string, std::string>& params, const std::string& key) {
    std::string fake = "x";
    for (const auto& [name, value] : params) {
        fake += "; " + name + "=\"";
        for (char c : value) { if (c == '\\' || c == '"') fake += '\\'; fake += c; }
        fake += '"';
    }
    return decodeHeader(mimeParameter(fake, key));
}
inline void classifyMimePart(MimePart& part) {
    part.inlineImage = isInlineImageType(part.mediaType) &&
        (!part.contentId.empty() || !part.location.empty() || part.disposition == "inline");
    if (part.disposition == "attachment") part.attachment = true;
    else if (part.inlineImage) part.attachment = false;
    else if (part.mediaType == "text/plain" || part.mediaType == "text/html") {
        if (!part.filename.empty() && part.disposition != "inline") part.attachment = true;
        else part.bodyText = true;
    } else part.attachment = true;
}
inline void collectBodyParts(const SExpr& node, const std::string& prefix, std::vector<MimePart>& out, int depth = 0) {
    if (!node.list || node.items.empty() || depth > 30) return;
    if (node.items[0].list) {
        // multipart: leading lists are child bodies, then subtype and extension fields
        std::size_t index = 0;
        for (; index < node.items.size() && node.items[index].list; ++index) {
            auto section = prefix.empty() ? std::to_string(index + 1) : prefix + "." + std::to_string(index + 1);
            collectBodyParts(node.items[index], section, out, depth + 1);
        }
        return;
    }
    auto type = lower(sAtom(node, 0)), subtype = lower(sAtom(node, 1));
    if (type.empty() || subtype.empty()) return;
    MimePart part;
    part.section = prefix.empty() ? "1" : prefix;
    part.mediaType = type == "image" && subtype == "jpg" ? "image/jpeg" : type + "/" + subtype;
    auto typeParams = node.items.size() > 2 ? sParams(node.items[2]) : std::map<std::string, std::string>{};
    if (typeParams.count("charset")) part.charset = lower(typeParams["charset"]);
    part.encoding = lower(sAtom(node, 5));
    auto size = sAtom(node, 6);
    try { part.size = size.empty() ? 0 : std::stoull(size); } catch (...) { part.size = 0; }
    part.contentId = trim(sAtom(node, 3));
    if (part.contentId.size() >= 2 && part.contentId.front() == '<' && part.contentId.back() == '>')
        part.contentId = part.contentId.substr(1, part.contentId.size() - 2);
    std::size_t extensionStart = 7;
    if (type == "text") extensionStart = 8;
    else if (part.mediaType == "message/rfc822") extensionStart = 10;
    // body-ext-1part: md5, disposition, language, location (in that order).
    const std::size_t dspIndex = extensionStart + 1, locIndex = extensionStart + 3;
    if (node.items.size() > dspIndex && node.items[dspIndex].list) {
        auto disposition = node.items[dspIndex];
        part.disposition = lower(sAtom(disposition, 0));
        if (disposition.items.size() > 1 && disposition.items[1].list) {
            part.filename = paramString(sParams(disposition.items[1]), "filename");
        }
    }
    if (part.filename.empty()) part.filename = paramString(typeParams, "filename");
    if (part.filename.empty()) part.filename = paramString(typeParams, "name");
    if (node.items.size() > locIndex) part.location = trim(sAtom(node, locIndex));
    classifyMimePart(part);
    out.push_back(std::move(part));
}
inline std::vector<MimePart> fetchBodyStructure(const Config& config, std::uint64_t uid) {
    auto id = std::to_string(uid);
    auto raw = requestImap(config, "UID FETCH " + id + " (UID BODYSTRUCTURE)", 2 * 1024 * 1024);
    std::string structure;
    for (const auto& record : parseFetch(raw))
        if (!record.bodyStructure.empty() && (record.uid == uid || !record.uid)) { structure = record.bodyStructure; break; }
    if (structure.empty()) throw std::runtime_error("Message no longer exists; refresh the inbox");
    std::size_t pos = 0;
    auto root = parseSExpr(structure, pos);
    std::vector<MimePart> parts;
    collectBodyParts(root, "", parts);
    return parts;
}
inline std::string fetchHeaderFields(const Config& config, std::uint64_t uid) {
    auto command = "UID FETCH " + std::to_string(uid) + " (UID BODY.PEEK[HEADER.FIELDS (DATE FROM TO SUBJECT SENDER)])";
    auto raw = requestImap(config, command, 262144);
    for (const auto& record : parseFetch(raw)) {
        if (record.uid && record.uid != uid) continue;
        auto it = record.literals.find("HEADER");
        if (it != record.literals.end()) return it->second;
        if (record.hasLiteral) return record.literal;
    }
    return "";
}
// libcurl's IMAP FETCH accepts only one literal per response, so each part is
// fetched with its own command on the reused authenticated connection. A short
// literal can complete before libcurl reads the trailing `UID n)` metadata, so
// records without a UID are still accepted: the command targets exactly one UID.
inline std::map<std::string, std::string> fetchPartLiterals(const Config& config, std::uint64_t uid,
                                                            const std::vector<std::string>& sections, std::size_t maxBytes) {
    std::map<std::string, std::string> result;
    for (const auto& section : sections) {
        auto command = "UID FETCH " + std::to_string(uid) + " (UID BODY.PEEK[" + section + "])";
        auto raw = requestImap(config, command, maxBytes + 65536);
        for (const auto& record : parseFetch(raw)) {
            if (record.uid && record.uid != uid) continue;
            auto it = record.literals.find(section);
            if (it != record.literals.end()) { result[section] = it->second; break; }
        }
    }
    return result;
}
inline std::string fetchAttachmentPart(const Config& config, std::uint64_t uid, const MimePart& part, std::size_t maxBytes) {
    auto limit = static_cast<std::uint64_t>(maxBytes);
    auto command = "UID FETCH " + std::to_string(uid) + " (UID BODY.PEEK[" + part.section + "])";
    auto raw = requestImap(config, command, maxBytes + 65536);
    for (const auto& record : parseFetch(raw)) {
        if (record.uid && record.uid != uid) continue;
        auto it = record.literals.find(part.section);
        if (it != record.literals.end()) {
            if (it->second.size() > limit) throw std::runtime_error("Attachment exceeds max_attachment_mb in config.ini");
            return it->second;
        }
    }
    throw std::runtime_error("Attachment part was not returned; it may have been removed");
}
struct FolderInfo {
    std::string name, attributes;
};
inline std::string parseImapAtom(const std::string& raw, std::size_t& pos, const std::string& password) {
    if (pos >= raw.size()) throw std::runtime_error("Truncated IMAP LIST response");
    if (raw[pos] == '(') {
        // LIST attributes are a parenthesized, space-separated flag list such as
        // (\HasNoChildren \Sent); keep it as one token instead of splitting on spaces.
        std::string out(1, raw[pos++]);
        bool quoted = false;
        while (pos < raw.size()) {
            char c = raw[pos++];
            out += c;
            if (quoted) {
                if (c == '\\' && pos < raw.size()) out += raw[pos++];
                else if (c == '"') quoted = false;
                continue;
            }
            if (c == '"') quoted = true;
            else if (c == ')') return out;
        }
        throw std::runtime_error("Truncated IMAP LIST attributes");
    }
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
struct FolderList {
    std::string delimiter;
    std::vector<FolderInfo> folders;
};
inline FolderList fetchFolders(const Config& config) {
    auto raw = requestImap(config, "LIST \"\" \"*\"", 4 * 1024 * 1024);
    FolderList result;
    bool sawRecord = false;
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
        // The delimiter tells clients how hierarchy levels are separated (for
        // example "/" on Dovecot/Gmail or "." on Courier); NIL or "" means flat.
        if (!sawRecord) {
            sawRecord = true;
            if (lower(delimiter) != "nil") result.delimiter = delimiter;
        }
        while (cursor < raw.size() && (raw[cursor] == ' ' || raw[cursor] == '\t')) ++cursor;
        auto name = parseImapAtom(raw, cursor, config.password);
        if (!name.empty()) result.folders.push_back({std::move(name), lower(attributes)});
        auto next = raw.find('\n', cursor);
        pos = next == std::string::npos ? raw.size() : next + 1;
    }
    return result;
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
// Manual read-state change requested from the message list. Body, attachment
// and raw-message downloads still use BODY.PEEK and never call this.
inline void markMessageSeen(const Config& config, std::uint64_t uid, bool seen) {
    if (!uid || uid > 0xffffffffULL) throw std::runtime_error("Invalid message UID");
    auto command = "UID STORE " + std::to_string(uid) + (seen ? " +FLAGS.SILENT (\\Seen)" : " -FLAGS.SILENT (\\Seen)");
    auto raw = requestImap(config, command, 65536);
    static const std::regex completed(R"(^[^*+ \t]+ OK(?: |$))", std::regex::icase);
    bool confirmed = false;
    std::istringstream lines(raw);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (std::regex_search(line, completed)) { confirmed = true; break; }
    }
    if (!confirmed) throw std::runtime_error("IMAP server did not confirm the read state change");
}
}
