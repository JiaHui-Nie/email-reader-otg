#pragma once
#include "idle.hpp"
#include "imap.hpp"
#include "pop3.hpp"

namespace mailapp {
// Exposes the IMAP implementation (src/imap.hpp) through MailBackend.
class ImapBackend final : public MailBackend {
public:
    std::string protocol() const override { return "imap"; }
    bool supportsSearch() const override { return true; }
    bool supportsFolders() const override { return true; }
    bool supportsSeenState() const override { return true; }
    bool supportsPush() const override { return true; }

    FolderList folders(const Config& config) const override { return fetchFolders(config); }
    std::vector<std::uint64_t> messageIds(const Config& config) const override { return fetchInboxIds(config); }
    std::vector<MailItem> headersForIds(const Config& config, const std::vector<std::uint64_t>& ids) const override {
        return fetchHeadersForIds(config, ids);
    }
    std::vector<std::uint64_t> searchIds(const Config& config, const std::string& query) const override {
        return fetchSearchIds(config, query);
    }
    std::vector<MimePart> bodyStructure(const Config& config, std::uint64_t id) const override {
        return fetchBodyStructure(config, id);
    }
    std::string headerFields(const Config& config, std::uint64_t id) const override {
        return fetchHeaderFields(config, id);
    }
    std::map<std::string, std::string> partLiterals(const Config& config, std::uint64_t id,
        const std::vector<std::string>& sections, std::size_t maxBytes) const override {
        return fetchPartLiterals(config, id, sections, maxBytes);
    }
    std::string attachmentPart(const Config& config, std::uint64_t id, const MimePart& part, std::size_t maxBytes) const override {
        return fetchAttachmentPart(config, id, part, maxBytes);
    }
    std::string fullMessage(const Config& config, std::uint64_t id) const override {
        return fetchMessage(config, id);
    }
    void markSeen(const Config& config, std::uint64_t id, bool seen) const override {
        markMessageSeen(config, id, seen);
    }
    std::unique_ptr<MailWatcher> createWatcher(const Config& config, std::function<void()> onChange) const override {
        return std::make_unique<IdleWatcher>(config, std::move(onChange));
    }
};

// POP3: single INBOX, no flags, no search, no folders and no push. Message
// bodies are downloaded whole and parsed locally (src/pop3.hpp).
class Pop3Backend final : public MailBackend {
public:
    std::string protocol() const override { return "pop3"; }
    bool supportsSearch() const override { return false; }
    bool supportsFolders() const override { return false; }
    bool supportsSeenState() const override { return false; }
    bool supportsPush() const override { return false; }

    FolderList folders(const Config& config) const override { return pop3Folders(config); }
    std::vector<std::uint64_t> messageIds(const Config& config) const override { return pop3MessageIds(config); }
    std::vector<MailItem> headersForIds(const Config& config, const std::vector<std::uint64_t>& ids) const override {
        return pop3HeadersForIds(config, ids);
    }
    std::vector<std::uint64_t> searchIds(const Config&, const std::string&) const override {
        throw UnsupportedOperation("Search is not supported for POP3 accounts");
    }
    std::vector<MimePart> bodyStructure(const Config& config, std::uint64_t id) const override {
        return pop3BodyStructure(config, id);
    }
    std::string headerFields(const Config& config, std::uint64_t id) const override {
        return pop3HeaderFields(config, id);
    }
    std::map<std::string, std::string> partLiterals(const Config& config, std::uint64_t id,
        const std::vector<std::string>& sections, std::size_t maxBytes) const override {
        return pop3PartLiterals(config, id, sections, maxBytes);
    }
    std::string attachmentPart(const Config& config, std::uint64_t id, const MimePart& part, std::size_t maxBytes) const override {
        return pop3AttachmentPart(config, id, part, maxBytes);
    }
    std::string fullMessage(const Config& config, std::uint64_t id) const override {
        return pop3FullMessage(config, id);
    }
    void markSeen(const Config&, std::uint64_t, bool) const override {
        throw UnsupportedOperation("Read state is not supported for POP3 accounts");
    }
};

inline const ImapBackend& imapBackend() {
    static const ImapBackend backend;
    return backend;
}

inline const Pop3Backend& pop3Backend() {
    static const Pop3Backend backend;
    return backend;
}

// Selects the protocol backend for an account from Config::protocol.
inline const MailBackend& mailBackend(const Config& config) {
    return config.protocol == "pop3" ? static_cast<const MailBackend&>(pop3Backend())
                                     : static_cast<const MailBackend&>(imapBackend());
}
}
