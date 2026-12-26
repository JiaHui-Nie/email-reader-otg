#pragma once
#include "config.hpp"
#include "mime.hpp"
#include <functional>
#include <stdexcept>

namespace mailapp {
// Protocol-neutral mailbox types shared by every backend and the web layer.
// `uid` is the backend's stable message identifier (IMAP UID, and for POP3 the
// mapped identifier the POP3 backend defines); lists are always newest first.
struct MailItem {
    std::uint64_t uid = 0, size = 0;
    bool seen = false;
    std::string subject, from, sender, to, date;
};

// Thrown when the selected protocol cannot perform a requested operation at
// all (for example changing the read state of a POP3 message). The web layer
// maps it to a 400 response instead of a server error.
class UnsupportedOperation : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Builds the list item fields from an RFC 822 header block. Shared by IMAP
// FETCH responses and POP3 TOP/RETR headers.
inline MailItem mailItemFromHeader(std::uint64_t uid, std::uint64_t size, bool seen, const std::string& rawHeader) {
    auto h = parseHeaders(rawHeader);
    MailItem item;
    item.uid = uid; item.size = size; item.seen = seen;
    item.subject = decodeHeader(header(h, "subject"));
    item.from = decodeHeader(header(h, "from"));
    item.sender = decodeHeader(header(h, "sender"));
    item.to = decodeHeader(header(h, "to"));
    item.date = decodeHeader(header(h, "date"));
    return item;
}

struct FolderInfo {
    std::string name, attributes;
};

struct FolderList {
    std::string delimiter;
    std::vector<FolderInfo> folders;
};

// Background new-mail watcher (IMAP IDLE). Protocols without server push do
// not create one, so the page falls back to request-driven refresh.
class MailWatcher {
public:
    virtual ~MailWatcher() = default;
    virtual void start() = 0;
    virtual void stop() = 0;
};

// Abstract mail protocol backend. Each method works on one account and
// mailbox (`Config::section` + `Config::mailbox`) and throws
// std::runtime_error with a user-facing message on failure.
class MailBackend {
public:
    virtual ~MailBackend() = default;
    // "imap" today; POP3 will report "pop3".
    virtual std::string protocol() const = 0;
    // Capability flags so the web layer can degrade features a protocol lacks
    // (for example POP3 has no server-side search or folder tree).
    virtual bool supportsSearch() const { return true; }
    virtual bool supportsFolders() const { return true; }
    virtual bool supportsSeenState() const { return true; }
    virtual bool supportsPush() const { return false; }

    // Folder tree advertised by the server; a single-mailbox protocol returns
    // an empty folder list with an empty delimiter.
    virtual FolderList folders(const Config& config) const = 0;
    // Complete list of message identifiers in the mailbox, newest first.
    virtual std::vector<std::uint64_t> messageIds(const Config& config) const = 0;
    // Headers for the given identifiers (one page or a few cache misses).
    virtual std::vector<MailItem> headersForIds(const Config& config, const std::vector<std::uint64_t>& ids) const = 0;
    // Full identifier list matching a search query, newest first.
    virtual std::vector<std::uint64_t> searchIds(const Config& config, const std::string& query) const = 0;

    // Reading a message by identifier. `sections` are backend body part ids
    // reported by bodyStructure; part data is keyed by the same ids.
    virtual std::vector<MimePart> bodyStructure(const Config& config, std::uint64_t id) const = 0;
    virtual std::string headerFields(const Config& config, std::uint64_t id) const = 0;
    virtual std::map<std::string, std::string> partLiterals(const Config& config, std::uint64_t id,
        const std::vector<std::string>& sections, std::size_t maxBytes) const = 0;
    virtual std::string attachmentPart(const Config& config, std::uint64_t id, const MimePart& part, std::size_t maxBytes) const = 0;
    // Complete raw RFC 822 message, used for .eml downloads.
    virtual std::string fullMessage(const Config& config, std::uint64_t id) const = 0;
    // Updates the read flag on the server.
    virtual void markSeen(const Config& config, std::uint64_t id, bool seen) const = 0;

    // Returns a watcher when the server supports push, otherwise nullptr.
    virtual std::unique_ptr<MailWatcher> createWatcher(const Config&, std::function<void()>) const { return nullptr; }
};
}
