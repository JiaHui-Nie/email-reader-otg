#pragma once
#include "idle.hpp"
#include "imap.hpp"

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

inline const ImapBackend& imapBackend() {
    static const ImapBackend backend;
    return backend;
}

// Selects the protocol backend for an account. Every account currently uses
// IMAP; POP3 selection plugs in here when its backend is added.
inline const MailBackend& mailBackend(const Config&) {
    return imapBackend();
}
}
