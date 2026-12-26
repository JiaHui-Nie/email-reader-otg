#pragma once
#include "common.hpp"

namespace mailapp {
// One IMAP account. [imap] is the default account; [imap.<name>] adds a named one.
struct Config {
    std::string section = "imap", name;
    std::string server, username, password, proxy;
    std::string security = "ssl", mailbox = "INBOX";
    int imapPort = 993, refreshSeconds = 30;
    int maxMessages = 50, maxMessageMb = 20, timeoutSeconds = 30, maxAttachmentMb = 50;
    bool loadRemoteImages = false, idle = false, highFidelity = false;
    bool ready() const { return !server.empty() && !username.empty() && !password.empty(); }
};

struct AppConfig {
    std::vector<Config> accounts;
    int httpPort = 8080;
    bool openBrowser = true;
    bool allowRemote = false;
    std::string accessPassword, bindAddress = "0.0.0.0";
    const Config* account(const std::string& section) const {
        for (const auto& item : accounts) if (lower(item.section) == lower(section)) return &item;
        return nullptr;
    }
    bool anyReady() const {
        for (const auto& item : accounts) if (item.ready()) return true;
        return false;
    }
    std::string redactAll(std::string value) const {
        for (const auto& item : accounts) {
            value = redact(redact(value, item.password), item.proxy);
        }
        if (!accessPassword.empty()) value = redact(value, accessPassword);
        return value;
    }
};

struct SectionValues {
    std::map<std::string, std::string> values;
    std::string str(const std::string& key, const std::string& fallback) const {
        auto it = values.find(key);
        return it == values.end() ? fallback : it->second;
    }
    int number(const std::string& label, const std::string& key, int fallback, int minimum, int maximum) const {
        auto value = str(key, std::to_string(fallback));
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
            throw std::runtime_error("config.ini: " + label + "." + key + " must be an integer");
        unsigned long n;
        try { n = std::stoul(value); } catch (...) { throw std::runtime_error("config.ini: " + label + "." + key + " is too large"); }
        if (n < static_cast<unsigned>(minimum) || n > static_cast<unsigned>(maximum))
            throw std::runtime_error("config.ini: " + label + "." + key + " must be " + std::to_string(minimum) + ".." + std::to_string(maximum));
        return static_cast<int>(n);
    }
    bool boolean(const std::string& label, const std::string& key, bool fallback) const {
        auto value = lower(str(key, fallback ? "true" : "false"));
        if (value == "true" || value == "1") return true;
        if (value == "false" || value == "0") return false;
        throw std::runtime_error("config.ini: " + label + "." + key + " must be true or false");
    }
};

inline std::string displayNameForSection(const std::string& section) {
    if (lower(section) == "imap") return "";
    auto name = section;
    if (name.size() > 4 && lower(name.substr(0, 4)) == "imap" &&
        (name[4] == '.' || name[4] == '_' || name[4] == '-')) name = name.substr(5);
    return name.empty() ? section : name;
}

inline std::string defaultConfigText() {
    return R"CONFIG(; Save this file as UTF-8. Values are not quoted; # and ; inside values are literal.
; Changes saved in the settings view take effect immediately; restart the program after editing this file manually.
; Lines starting with ; or # are comments.

[http]
; Web port for the local page.
port = 8080
; Allow phones and other devices on the same network to open the page;
; false (default) listens on 127.0.0.1 only.
; Remote access requires access_password; traffic is plain HTTP, so use only trusted networks.
allow_remote = false
; Login password for remote access; required when allow_remote = true.
access_password = 
; IP address to listen on when allow_remote = true; 0.0.0.0 listens on all interfaces.
bind = 0.0.0.0
; Open the default browser automatically on startup.
open_browser = true

[imap]
; Hostname only, for example imap.qq.com or imap.163.com
server = 
port = 993
username = 
; Use the IMAP authorization/app password supplied by your mailbox provider.
password = 
; ssl = implicit TLS (usually 993); starttls = required STARTTLS (usually 143).
security = ssl
; Optional proxy: empty uses http_proxy/https_proxy/ALL_PROXY environment variables;
; set a URL such as http://127.0.0.1:7890, or `none` to disable proxying. Local addresses bypass the proxy.
proxy = 
; Mailbox folder to read first, usually INBOX; non-ASCII names use the IMAP folder name.
mailbox = INBOX
; Minimum refresh interval in seconds (1-86400).
refresh_interval = 30
max_messages = 50
max_message_mb = 20
; Attachment download limit per file; attachments do not count toward max_message_mb.
max_attachment_mb = 50
timeout = 30
; HTML mode blocks remote images by default; set true for this account to load them directly.
load_remote_images = false
; High-fidelity HTML mode (default false): keep external CSS, web fonts, inline SVG and Outlook VML/comments.
high_fidelity = false
; Real-time new-mail push via IMAP IDLE (default false; needs server IDLE support, falls back to polling).
idle = false

; Additional accounts use named sections such as [imap.Work], with the same keys
; as [imap]. A section name is shown in the sidebar account switcher and settings.
; [imap.Work]
; server = imap.example.com
; port = 993
; username = work@example.com
; password = your_imap_app_password
; security = ssl
)CONFIG";
}

inline AppConfig parseConfigText(std::string text) {
    if (text.find('\0') != std::string::npos) throw std::runtime_error("config.ini: NUL bytes are not allowed");
    if (starts(text, "\xEF\xBB\xBF")) text.erase(0, 3);
    std::map<std::string, SectionValues> sections;
    std::map<std::string, std::string> sectionCase;
    std::string section;
    int lineNumber = 0;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        ++lineNumber;
        auto cleaned = trim(line);
        if (cleaned.empty() || cleaned[0] == ';' || cleaned[0] == '#') continue;
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            auto raw = trim(cleaned.substr(1, cleaned.size() - 2));
            if (raw.empty()) throw std::runtime_error("config.ini: empty section on line " + std::to_string(lineNumber));
            section = lower(raw);
            if (!sectionCase.count(section)) sectionCase[section] = raw;
            sections[section];
            continue;
        }
        if (section.empty()) throw std::runtime_error("config.ini: key outside any section on line " + std::to_string(lineNumber));
        auto eq = cleaned.find('=');
        if (eq == std::string::npos) throw std::runtime_error("config.ini: invalid syntax on line " + std::to_string(lineNumber));
        auto key = lower(trim(cleaned.substr(0, eq)));
        if (sections[section].values.count(key)) throw std::runtime_error("config.ini: duplicate key " + section + "." + key);
        sections[section].values[key] = trim(cleaned.substr(eq + 1));
    }
    AppConfig app;
    auto http = sections.count("http") ? sections["http"] : SectionValues{};
    app.httpPort = http.number("http", "port", 8080, 1, 65535);
    app.openBrowser = http.boolean("http", "open_browser", true);
    app.allowRemote = http.boolean("http", "allow_remote", false);
    app.accessPassword = http.str("access_password", "");
    app.bindAddress = http.str("bind", "0.0.0.0");
    if (app.accessPassword.find_first_of("\r\n") != std::string::npos) throw std::runtime_error("config.ini: invalid http.access_password");
    if (app.bindAddress.empty() || app.bindAddress.find_first_not_of("0123456789abcdefABCDEF.:") != std::string::npos)
        throw std::runtime_error("config.ini: http.bind must be an IP address such as 0.0.0.0");
    // Exposing the mailbox beyond this computer requires an access password.
    if (app.allowRemote && app.accessPassword.empty())
        throw std::runtime_error("config.ini: http.allow_remote = true requires http.access_password");

    for (const auto& [key, values] : sections) {
        if (key == "http") continue;
        if (key != "imap" && !(key.size() > 4 && key.substr(0, 4) == "imap" &&
                               (key[4] == '.' || key[4] == '_' || key[4] == '-'))) continue;
        Config c;
        c.section = sectionCase[key];
        c.name = displayNameForSection(c.section);
        c.server = values.str("server", "");
        c.username = values.str("username", "");
        c.password = values.str("password", "");
        c.security = lower(values.str("security", "ssl"));
        if (c.security != "ssl" && c.security != "starttls" && c.security != "none")
            throw std::runtime_error("config.ini: " + c.section + ".security must be ssl, starttls, or none");
        c.imapPort = values.number(c.section, "port", c.security == "ssl" ? 993 : 143, 1, 65535);
        c.refreshSeconds = values.number(c.section, "refresh_interval", 30, 1, 86400);
        c.maxMessages = values.number(c.section, "max_messages", 50, 1, 200);
        c.maxMessageMb = values.number(c.section, "max_message_mb", 20, 1, 100);
        c.maxAttachmentMb = values.number(c.section, "max_attachment_mb", 50, 1, 2048);
        c.timeoutSeconds = values.number(c.section, "timeout", 30, 5, 300);
        c.mailbox = values.str("mailbox", "INBOX");
        c.proxy = values.str("proxy", "");
        if (c.proxy.find_first_of("\r\n") != std::string::npos || c.proxy.find('\0') != std::string::npos)
            throw std::runtime_error("config.ini: invalid " + c.section + ".proxy");
        c.loadRemoteImages = values.boolean(c.section, "load_remote_images", false);
        c.idle = values.boolean(c.section, "idle", false);
        c.highFidelity = values.boolean(c.section, "high_fidelity", false);
        if (!c.server.empty() && c.server.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:[]_") != std::string::npos)
            throw std::runtime_error("config.ini: " + c.section + ".server must be a hostname or IP address, without a URL scheme or path");
        if (c.username.find(':') != std::string::npos || c.username.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("config.ini: invalid " + c.section + ".username");
        if (c.mailbox.empty()) throw std::runtime_error("config.ini: " + c.section + ".mailbox cannot be empty");
        app.accounts.push_back(std::move(c));
    }
    // Keep the default [imap] account first so existing single-account setups behave identically.
    std::stable_sort(app.accounts.begin(), app.accounts.end(), [](const Config& a, const Config& b) {
        return (lower(a.section) == "imap") > (lower(b.section) == "imap");
    });
    return app;
}

inline AppConfig loadConfig(const fs::path& path) { return parseConfigText(readFile(path)); }

inline void writeConfigText(const fs::path& path, const std::string& text) {
    auto temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("Cannot write config file: " + path.u8string());
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        if (!out) {
            std::error_code ignored;
            fs::remove(temp, ignored);
            throw std::runtime_error("Cannot write config file: " + path.u8string());
        }
    }
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) {
        fs::remove(path, ec);
        ec.clear();
        fs::rename(temp, path, ec);
    }
    if (ec) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw std::runtime_error("Cannot replace config file: " + path.u8string() + ": " + ec.message());
    }
}

struct ConfigUpdate {
    std::string section, key, value;
};

// Applies key/value updates to the config text in place, keeping comments,
// ordering and unrelated sections intact. Missing keys are appended to their
// section and missing sections are added at the end of the file.
inline std::string patchConfigText(const std::string& original, const std::vector<ConfigUpdate>& updates) {
    auto newline = original.find("\r\n") != std::string::npos ? std::string("\r\n") : std::string("\n");
    std::vector<std::string> lines;
    for (std::size_t start = 0; start < original.size();) {
        auto end = original.find('\n', start);
        if (end == std::string::npos) {
            lines.push_back(original.substr(start));
            break;
        }
        auto line = original.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
        start = end + 1;
    }
    struct SectionInfo {
        std::size_t headerLine = 0, lastKeyLine = 0;
        bool present = false;
    };
    std::map<std::string, SectionInfo> sections;
    std::map<std::string, std::size_t> keyLines;
    std::string current;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        auto cleaned = trim(lines[i]);
        if (cleaned.empty() || cleaned[0] == ';' || cleaned[0] == '#') continue;
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            auto name = trim(cleaned.substr(1, cleaned.size() - 2));
            current = lower(name);
            auto& info = sections[current];
            if (!info.present) {
                info.headerLine = i;
                info.lastKeyLine = i;
                info.present = true;
            }
            continue;
        }
        auto eq = cleaned.find('=');
        if (eq == std::string::npos || current.empty()) continue;
        auto key = lower(trim(cleaned.substr(0, eq)));
        keyLines[current + '\x1f' + key] = i;
        sections[current].lastKeyLine = i;
    }
    struct Group {
        std::string section, lowerSection;
        std::vector<ConfigUpdate> values;
        std::map<std::string, std::size_t> index;
    };
    std::vector<Group> groups;
    std::map<std::string, std::size_t> groupIndex;
    for (const auto& update : updates) {
        auto sl = lower(update.section);
        auto kl = lower(update.key);
        auto found = groupIndex.find(sl);
        if (found == groupIndex.end()) {
            groupIndex[sl] = groups.size();
            Group group;
            group.section = update.section;
            group.lowerSection = sl;
            groups.push_back(std::move(group));
            found = groupIndex.find(sl);
        }
        auto& group = groups[found->second];
        auto existing = group.index.find(kl);
        if (existing == group.index.end()) {
            group.index[kl] = group.values.size();
            group.values.push_back(update);
        } else {
            group.values[existing->second].value = update.value;
        }
    }
    std::map<std::size_t, std::string> replacements;
    std::map<std::size_t, std::vector<std::string>> inserts;
    std::vector<std::string> extraLines;
    for (const auto& group : groups) {
        auto found = sections.find(group.lowerSection);
        if (found == sections.end()) {
            if (!extraLines.empty() || !lines.empty()) extraLines.push_back("");
            extraLines.push_back("[" + group.section + "]");
            for (const auto& update : group.values) extraLines.push_back(lower(update.key) + " = " + update.value);
            continue;
        }
        for (const auto& update : group.values) {
            auto kl = lower(update.key);
            auto lineKey = group.lowerSection + '\x1f' + kl;
            auto known = keyLines.find(lineKey);
            std::string line = kl + " = " + update.value;
            if (known != keyLines.end()) replacements[known->second] = std::move(line);
            else inserts[found->second.lastKeyLine].push_back(std::move(line));
        }
    }
    std::vector<std::string> out;
    out.reserve(lines.size() + extraLines.size() + 16);
    for (std::size_t i = 0; i < lines.size(); ++i) {
        auto replaced = replacements.find(i);
        out.push_back(replaced == replacements.end() ? lines[i] : replaced->second);
        auto inserted = inserts.find(i);
        if (inserted != inserts.end()) {
            for (const auto& line : inserted->second) out.push_back(line);
        }
    }
    out.insert(out.end(), extraLines.begin(), extraLines.end());
    std::string result;
    for (const auto& line : out) {
        result += line;
        result += newline;
    }
    return result;
}

// Loads config.ini, first writing the commented default template when the file does not exist yet.
inline AppConfig loadOrCreateConfig(const fs::path& path) {
    std::error_code ec;
    bool exists = fs::exists(path, ec);
    if (ec) throw std::runtime_error("Cannot check config file: " + path.u8string() + ": " + ec.message());
    if (!exists) {
        auto text = defaultConfigText();
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("Cannot create default config file: " + path.u8string());
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        if (!out) throw std::runtime_error("Cannot write default config file: " + path.u8string());
        log("INFO", "Created default config: " + path.u8string());
    }
    return loadConfig(path);
}
}
