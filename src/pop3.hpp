#pragma once
#include "mail.hpp"
#include <curl/curl.h>
#include <algorithm>
#include <cstdlib>
#include <limits>
#include <set>

namespace mailapp {
// ---- POP3 backend (RFC 1939) ----
// A POP3 account has one maildrop (INBOX). There are no folders, flags, search
// or push: message headers are fetched with TOP, full messages with RETR and
// the MIME tree is parsed locally. libcurl's POP3 handler keeps one
// authenticated connection per worker thread alive between commands.

inline bool curlSupportsPop3() {
    auto version = curl_version_info(CURLVERSION_NOW);
    bool pop3 = false, pop3s = false;
    for (auto protocol = version->protocols; protocol && *protocol; ++protocol) {
        if (std::string(*protocol) == "pop3") pop3 = true;
        if (std::string(*protocol) == "pop3s") pop3s = true;
    }
    return pop3 && pop3s && (version->features & CURL_VERSION_SSL) != 0;
}

struct Pop3Response {
    std::string data;
    std::size_t limit;
    bool tooLarge = false, allocationFailed = false;
};

inline std::size_t receivePop3Body(char* data, std::size_t size, std::size_t count, void* context) noexcept {
    auto& response = *static_cast<Pop3Response*>(context);
    if (size && count > std::numeric_limits<std::size_t>::max() / size) {
        response.tooLarge = true;
        return 0;
    }
    auto bytes = size * count;
    if (!bytes) return 0;
    if (bytes > response.limit - response.data.size()) {
        response.tooLarge = true;
        return 0;
    }
    try { response.data.append(data, bytes); }
    catch (...) { response.allocationFailed = true; return 0; }
    return bytes;
}

// Failure of one POP3 command; `code` keeps the libcurl status so callers can
// tell a rejected command (CURLE_WEIRD_SERVER_REPLY) from transport errors.
struct Pop3RequestError : public std::runtime_error {
    CURLcode code;
    Pop3RequestError(CURLcode status, const std::string& message) : std::runtime_error(message), code(status) {}
};

// Reuses one easy handle per thread so the authenticated POP3 connection stays
// alive across commands; easy handles are not safe to share between threads.
struct Pop3Connection {
    CURL* handle = nullptr;
    std::string fingerprint;
    bool broken = false;
    Pop3Connection() = default;
    ~Pop3Connection() { if (handle) curl_easy_cleanup(handle); }
    Pop3Connection(const Pop3Connection&) = delete;
    Pop3Connection& operator=(const Pop3Connection&) = delete;

    static std::string keyFor(const Config& c) {
        return lower(c.section) + '|' + lower(c.server) + ':' + std::to_string(c.imapPort) + '|' + c.username + '|' + c.password
             + '|' + lower(c.security) + '|' + lower(c.proxy);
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
        if (handle) curl_easy_setopt(handle, CURLOPT_WRITEDATA, nullptr);
    }
    void drop() { broken = true; }
};

inline Pop3Connection& pop3Connection() {
    static thread_local Pop3Connection connection;
    return connection;
}

inline std::string pop3ErrorMessage(const Config& c, const std::string& command, CURLcode status, const char* error) {
    auto verb = command.substr(0, command.find(' '));
    std::string reason;
    switch (status) {
        case CURLE_COULDNT_RESOLVE_HOST: reason = "Cannot resolve POP3 server"; break;
        case CURLE_COULDNT_CONNECT: reason = "Cannot connect to POP3 server/port"; break;
        case CURLE_OPERATION_TIMEDOUT: reason = "POP3 request timed out"; break;
        case CURLE_SSL_CONNECT_ERROR: reason = "TLS handshake failed; check security mode and port"; break;
        case CURLE_PEER_FAILED_VERIFICATION: reason = "TLS certificate verification failed"; break;
        case CURLE_LOGIN_DENIED: reason = "POP3 login failed; check account, app password, and whether POP3 is enabled"; break;
        case CURLE_WEIRD_SERVER_REPLY:
            reason = (verb == "RETR" || verb == "TOP")
                ? "POP3 server rejected the request; the message may have been removed"
                : "POP3 server rejected the " + verb + " command";
            break;
        default: reason = "POP3 request failed (libcurl " + std::to_string(status) + ')';
    }
    std::string detail = error && error[0] ? std::string(error) : (status == CURLE_WEIRD_SERVER_REPLY ? std::string() : std::string(curl_easy_strerror(status)));
    detail = trim(redact(redact(detail, c.password), c.proxy));
    if (!detail.empty()) reason += ": " + detail;
    return reason;
}

inline std::string pop3Request(const Config& c, const std::string& command, std::size_t maxBytes) {
    if (!curlSupportsPop3()) throw std::runtime_error("libcurl was built without POP3 support");
    Pop3Response response{{}, maxBytes};
    char error[CURL_ERROR_SIZE]{};
    auto& connection = pop3Connection();
    // Any failure can leave unread bytes on the wire; discard the connection
    // before the next command instead of reusing a desynchronized session.
    struct Guard { Pop3Connection& connection; bool drop = true; ~Guard() { if (drop) connection.drop(); } } guard{connection};
    CURL* curl = connection.acquire(c);
    auto host = c.server;
    if (host.find(':') != std::string::npos && host.front() != '[') host = '[' + host + ']';
    auto url = std::string(c.security == "ssl" ? "pop3s://" : "pop3://") + host + ':' + std::to_string(c.imapPort) + '/';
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
    option(CURLOPT_WRITEFUNCTION, receivePop3Body);
    option(CURLOPT_WRITEDATA, &response);
    auto status = curl_easy_perform(curl);
    connection.detachCallbacks();
    if (response.tooLarge) throw std::runtime_error("POP3 response exceeds the configured size limit");
    if (response.allocationFailed) throw std::runtime_error("Cannot allocate memory for the POP3 response");
    if (status != CURLE_OK) throw Pop3RequestError(status, pop3ErrorMessage(c, command, status, error));
    guard.drop = false;
    return std::move(response.data);
}

inline std::vector<std::string> pop3Lines(const std::string& raw) {
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        auto end = raw.find('\n', pos);
        if (end == std::string::npos) end = raw.size();
        auto line = raw.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) lines.push_back(std::move(line));
        pos = std::min(raw.size(), end + 1);
    }
    return lines;
}

// FNV-1a 32-bit hash of a UIDL string: stable across sessions and servers' own
// message renumbering. Zero is reserved (never a valid message id).
inline std::uint32_t pop3UidHash(const std::string& text) {
    std::uint32_t hash = 2166136261u;
    for (unsigned char c : text) {
        hash ^= c;
        hash *= 16777619u;
    }
    return hash ? hash : 1u;
}

struct Pop3Entry {
    unsigned seq = 0;
    std::uint64_t uid = 0, size = 0;
};

struct Pop3Directory {
    std::vector<Pop3Entry> entries;                    // ascending message number (oldest first)
    std::map<std::uint64_t, unsigned> seqByUid;
    bool uidl = false;                                 // false: ids fall back to message numbers
};

inline std::string pop3AccountKey(const Config& c) {
    return Pop3Connection::keyFor(c);
}

// Reads LIST (message numbers and sizes) and UIDL when the server supports it.
// Message ids are UIDL hashes so they survive renumbering; servers without
// UIDL fall back to the message number, which is only stable until a deletion.
inline Pop3Directory pop3Directory(const Config& c) {
    Pop3Directory result;
    auto listRaw = pop3Request(c, "LIST", 4 * 1024 * 1024);
    std::vector<Pop3Entry> entries;
    for (const auto& line : pop3Lines(listRaw)) {
        std::istringstream fields(line);
        unsigned seq = 0;
        std::uint64_t size = 0;
        if (fields >> seq >> size && seq > 0) entries.push_back({seq, 0, size});
    }
    std::sort(entries.begin(), entries.end(), [](const Pop3Entry& a, const Pop3Entry& b) { return a.seq < b.seq; });
    if (entries.empty()) return result;

    std::map<unsigned, std::string> uniqueIds;
    bool uidl = true;
    try {
        for (const auto& line : pop3Lines(pop3Request(c, "UIDL", 4 * 1024 * 1024))) {
            std::istringstream fields(line);
            unsigned seq = 0;
            std::string id;
            if (fields >> seq >> id && seq > 0) uniqueIds[seq] = id;
        }
    } catch (const Pop3RequestError& e) {
        // -ERR to UIDL: RFC 1939 makes UIDL optional.
        if (e.code != CURLE_WEIRD_SERVER_REPLY) throw;
        uidl = false;
    }
    if (uidl) for (const auto& entry : entries) if (!uniqueIds.count(entry.seq)) { uidl = false; break; }

    std::set<std::uint64_t> used;
    for (auto& entry : entries) {
        std::uint64_t uid = entry.seq;
        if (uidl) {
            const auto& id = uniqueIds[entry.seq];
            std::uint32_t hash = pop3UidHash(id);
            int salt = 0;
            while (used.count(hash)) hash = pop3UidHash(id + '#' + std::to_string(++salt));
            uid = hash;
        }
        used.insert(uid);
        entry.uid = uid;
    }
    result.uidl = uidl;
    result.entries = std::move(entries);
    for (const auto& entry : result.entries) result.seqByUid[entry.uid] = entry.seq;
    return result;
}

inline unsigned pop3SeqFor(const Pop3Directory& directory, std::uint64_t uid) {
    auto found = directory.seqByUid.find(uid);
    if (found == directory.seqByUid.end()) throw std::runtime_error("Message no longer exists; refresh the inbox");
    return found->second;
}

// Thread-local short-lived cache of downloaded messages. One message read makes
// several backend calls (body structure, header fields, part literals); they
// all share the single RETR download. Only the newest few messages are kept.
struct Pop3CachedMessage {
    std::string raw;
    bool parsed = false;
    ParsedMime mime;
    std::uint64_t stamp = 0;
};

struct Pop3MessageCache {
    static constexpr std::size_t kMaxEntries = 3;
    static constexpr std::size_t kMaxBytes = 64 * 1024 * 1024;
    std::map<std::string, Pop3CachedMessage> entries;
    std::uint64_t tick = 0, bytes = 0;

    void evictOldest() {
        auto oldest = entries.end();
        for (auto it = entries.begin(); it != entries.end(); ++it)
            if (oldest == entries.end() || it->second.stamp < oldest->second.stamp) oldest = it;
        if (oldest == entries.end()) return;
        bytes -= oldest->second.raw.size();
        entries.erase(oldest);
    }
};

inline Pop3MessageCache& pop3MessageCache() {
    static thread_local Pop3MessageCache cache;
    return cache;
}

inline Pop3CachedMessage& pop3Message(const Config& c, std::uint64_t uid) {
    auto& cache = pop3MessageCache();
    auto key = pop3AccountKey(c) + '|' + std::to_string(uid);
    auto found = cache.entries.find(key);
    if (found != cache.entries.end()) {
        found->second.stamp = ++cache.tick;
        return found->second;
    }
    auto directory = pop3Directory(c);
    auto seq = pop3SeqFor(directory, uid);
    auto limit = static_cast<std::size_t>(c.maxMessageMb) * 1024 * 1024;
    std::string raw;
    try {
        raw = pop3Request(c, "RETR " + std::to_string(seq), limit + 65536);
    } catch (const Pop3RequestError& e) {
        // -ERR to RETR means the message vanished between LIST and RETR.
        if (e.code == CURLE_WEIRD_SERVER_REPLY) throw std::runtime_error("Message no longer exists; refresh the inbox");
        throw;
    }
    if (raw.size() > limit) throw std::runtime_error("Message exceeds max_message_mb in config.ini");
    while (!cache.entries.empty() &&
           (cache.entries.size() >= Pop3MessageCache::kMaxEntries ||
            (cache.entries.size() >= 1 && cache.bytes + raw.size() > Pop3MessageCache::kMaxBytes))) {
        cache.evictOldest();
    }
    Pop3CachedMessage message;
    message.raw = std::move(raw);
    message.stamp = ++cache.tick;
    cache.bytes += message.raw.size();
    auto inserted = cache.entries.emplace(std::move(key), std::move(message));
    return inserted.first->second;
}

inline const ParsedMime& pop3Parsed(const Config& c, std::uint64_t uid) {
    auto& message = pop3Message(c, uid);
    if (!message.parsed) {
        message.mime = parseMimeTree(message.raw);
        message.parsed = true;
    }
    return message.mime;
}

// Header block of one message: TOP n 0 when the server supports it, otherwise
// the full message is fetched once (and then serves reading and downloading).
inline MailItem pop3HeaderItem(const Config& c, const Pop3Entry& entry) {
    auto seq = entry.seq;
    static thread_local std::map<std::string, bool> noTop;
    auto key = pop3AccountKey(c);
    std::string header;
    bool fetched = false;
    if (!noTop[key]) {
        try {
            header = pop3Request(c, "TOP " + std::to_string(seq) + " 0", 1024 * 1024);
            fetched = true;
        } catch (const Pop3RequestError& e) {
            if (e.code != CURLE_WEIRD_SERVER_REPLY) throw;
            noTop[key] = true;
        }
    }
    if (!fetched) header = splitMessage(pop3Message(c, entry.uid).raw).first;
    return mailItemFromHeader(entry.uid, entry.size, false, header);
}

inline std::vector<std::uint64_t> pop3MessageIds(const Config& c) {
    auto directory = pop3Directory(c);
    std::vector<std::uint64_t> ids;
    ids.reserve(directory.entries.size());
    // POP3 numbers messages oldest first; the list is always newest first.
    for (auto it = directory.entries.rbegin(); it != directory.entries.rend(); ++it) ids.push_back(it->uid);
    return ids;
}

inline std::vector<MailItem> pop3HeadersForIds(const Config& c, const std::vector<std::uint64_t>& ids) {
    std::vector<MailItem> items;
    if (ids.empty()) return items;
    auto directory = pop3Directory(c);
    for (auto it = directory.entries.rbegin(); it != directory.entries.rend(); ++it) {
        if (std::find(ids.begin(), ids.end(), it->uid) == ids.end()) continue;
        items.push_back(pop3HeaderItem(c, *it));
    }
    return items;
}

inline FolderList pop3Folders(const Config&) {
    FolderList result;
    result.folders.push_back({"INBOX", ""});
    return result;
}

inline std::vector<MimePart> pop3BodyStructure(const Config& c, std::uint64_t uid) {
    return pop3Parsed(c, uid).parts;
}

inline std::string pop3HeaderFields(const Config& c, std::uint64_t uid) {
    return pop3Parsed(c, uid).header;
}

inline std::map<std::string, std::string> pop3PartLiterals(const Config& c, std::uint64_t uid,
                                                           const std::vector<std::string>& sections, std::size_t maxBytes) {
    const auto& mime = pop3Parsed(c, uid);
    std::map<std::string, std::string> result;
    for (const auto& section : sections) {
        auto found = mime.literals.find(section);
        if (found == mime.literals.end()) continue;
        if (found->second.size() > maxBytes) throw std::runtime_error("Message body and inline images exceed max_message_mb in config.ini");
        result[section] = found->second;
    }
    return result;
}

inline std::string pop3AttachmentPart(const Config& c, std::uint64_t uid, const MimePart& part, std::size_t maxBytes) {
    const auto& mime = pop3Parsed(c, uid);
    auto found = mime.literals.find(part.section);
    if (found == mime.literals.end()) throw std::runtime_error("Attachment part was not returned; it may have been removed");
    if (found->second.size() > maxBytes) throw std::runtime_error("Attachment exceeds max_attachment_mb in config.ini");
    return found->second;
}

inline std::string pop3FullMessage(const Config& c, std::uint64_t uid) {
    auto& message = pop3Message(c, uid);
    auto limit = static_cast<std::uint64_t>(c.maxMessageMb) * 1024 * 1024;
    if (message.raw.size() > limit) throw std::runtime_error("Message exceeds max_message_mb in config.ini");
    return message.raw;
}
}
