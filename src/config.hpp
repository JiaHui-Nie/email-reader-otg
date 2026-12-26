#pragma once
#include <cctype>
#include "common.hpp"

namespace mailapp {
// One mail account. [imap] is the default account; [imap.<name>] adds a named
// one. [pop3] / [pop3.<name>] sections are POP3 accounts; the explicit
// `protocol` key (imap or pop3) overrides the section prefix.
struct Config {
    std::string section = "imap", name;
    std::string protocol = "imap";
    std::string server, username, password, proxy;
    std::string security = "ssl", mailbox = "INBOX";
    int imapPort = 993, refreshSeconds = 30;
    int maxMessageMb = 20, timeoutSeconds = 30, maxAttachmentMb = 50;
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
    auto low = lower(section);
    if (low == "imap" || low == "pop3") return "";
    auto name = section;
    auto prefix = lower(name.substr(0, std::min<std::size_t>(4, name.size())));
    if (name.size() > 4 && (prefix == "imap" || prefix == "pop3") &&
        (name[4] == '.' || name[4] == '_' || name[4] == '-')) name = name.substr(5);
    return name.empty() ? section : name;
}

// Account sections are [imap], [imap.<name>], [pop3] and [pop3.<name>].
inline bool accountSectionName(const std::string& lowerName) {
    if (lowerName == "imap" || lowerName == "pop3") return true;
    if (lowerName.size() < 6) return false;
    if (lowerName.compare(0, 4, "imap") != 0 && lowerName.compare(0, 4, "pop3") != 0) return false;
    char separator = lowerName[4];
    if (separator != '.' && separator != '_' && separator != '-') return false;
    for (std::size_t i = 5; i < lowerName.size(); ++i) {
        auto c = static_cast<unsigned char>(lowerName[i]);
        if (!std::isalnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

// Protocol implied by the section name when no explicit `protocol` key is set.
inline std::string protocolForSection(const std::string& section) {
    return lower(section).compare(0, 4, "pop3") == 0 ? "pop3" : "imap";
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
; Protocol for this account: imap or pop3. Sections named [pop3] / [pop3.Name]
; default to pop3 when this key is omitted.
protocol = imap
; Hostname only, for example imap.qq.com or imap.163.com (POP3: pop3.qq.com)
server = 
; IMAP: 993 with ssl, 143 with starttls. POP3: 995 with ssl, 110 with starttls.
port = 993
username = 
; Use the IMAP/POP3 authorization/app password supplied by your mailbox provider.
password = 
; ssl = implicit TLS (IMAP 993, POP3 995); starttls = required STARTTLS (IMAP 143, POP3 110); none = plain.
security = ssl
; Optional proxy: empty uses http_proxy/https_proxy/ALL_PROXY environment variables;
; set a URL such as http://127.0.0.1:7890, or `none` to disable proxying. Local addresses bypass the proxy.
proxy = 
; Mailbox folder to read first, usually INBOX; non-ASCII names use the IMAP folder name. Ignored by POP3.
mailbox = INBOX
; Minimum refresh interval in seconds (1-86400).
refresh_interval = 30
max_message_mb = 20
; Attachment download limit per file; attachments do not count toward max_message_mb.
max_attachment_mb = 50
timeout = 30
; HTML mode blocks remote images by default; set true for this account to load them directly.
load_remote_images = false
; High-fidelity HTML mode (default false): keep external CSS, web fonts, inline SVG and Outlook VML/comments.
high_fidelity = false
; Real-time new-mail push via IMAP IDLE (default false; needs server IDLE support, falls back to polling). Ignored by POP3.
idle = false

; Additional accounts use named sections such as [imap.Work], with the same keys
; as [imap]. A section name is shown in the sidebar account switcher and settings.
; Set protocol = pop3 (or name the section [pop3.Work]) for a POP3 account.
; [imap.Work]
; server = imap.example.com
; port = 993
; username = work@example.com
; password = your_imap_app_password
; security = ssl
; [pop3.Personal]
; protocol = pop3
; server = pop3.example.com
; port = 995
; username = personal@example.com
; password = your_pop3_app_password
; security = ssl
)CONFIG";
}

struct ConfigParseResult {
    AppConfig app;
    bool needsRewrite = false;
    std::vector<std::string> warnings;
};

inline const std::vector<std::string>& httpConfigKeys() {
    static const std::vector<std::string> keys = {
        "port", "allow_remote", "access_password", "bind", "open_browser"
    };
    return keys;
}

inline const std::vector<std::string>& accountConfigKeys() {
    static const std::vector<std::string> keys = {
        "protocol", "server", "port", "username", "password", "security", "proxy", "mailbox",
        "refresh_interval", "max_message_mb", "max_attachment_mb", "timeout",
        "load_remote_images", "high_fidelity", "idle"
    };
    return keys;
}

// Parses config.ini text. Strict mode keeps the old settings-save validation
// behaviour (invalid values throw, unknown keys are ignored). Tolerant mode is
// used when loading the file at startup: bad entries are skipped and fall back
// to defaults, missing keys are filled in, and any such problem marks the result
// for rewriting in the current template. Passwords never appear in warnings.
inline ConfigParseResult parseConfigDetailed(std::string text, bool strict) {
    if (text.find('\0') != std::string::npos) throw std::runtime_error("config.ini: NUL bytes are not allowed");
    if (starts(text, "\xEF\xBB\xBF")) text.erase(0, 3);
    ConfigParseResult result;
    std::map<std::string, SectionValues> sections;
    std::map<std::string, std::set<std::string>> present;
    std::map<std::string, std::string> sectionCase;
    auto note = [&](const std::string& message, bool unknownItem = false) {
        if (strict) {
            if (unknownItem) return;
            throw std::runtime_error(message);
        }
        result.warnings.push_back(message);
        result.needsRewrite = true;
    };
    std::string section;
    bool skippingSection = false;
    int lineNumber = 0;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        ++lineNumber;
        auto cleaned = trim(line);
        if (cleaned.empty() || cleaned[0] == ';' || cleaned[0] == '#') continue;
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            auto raw = trim(cleaned.substr(1, cleaned.size() - 2));
            if (raw.empty()) {
                if (strict) throw std::runtime_error("config.ini: empty section on line " + std::to_string(lineNumber));
                note("config.ini: line " + std::to_string(lineNumber) + ": empty section header skipped");
                section.clear();
                skippingSection = true;
                continue;
            }
            bool validName = true;
            for (unsigned char c : raw) if (!std::isalnum(c) && c != '.' && c != '_' && c != '-') validName = false;
            if (!validName) {
                if (strict) throw std::runtime_error("config.ini: invalid section name on line " + std::to_string(lineNumber));
                note("config.ini: line " + std::to_string(lineNumber) + ": invalid section name skipped");
                section.clear();
                skippingSection = true;
                continue;
            }
            auto low = lower(raw);
            if (low != "http" && !accountSectionName(low)) {
                // Unknown sections are ignored; a rewrite drops them.
                note("config.ini: line " + std::to_string(lineNumber) + ": unknown section ignored", true);
                section.clear();
                skippingSection = true;
                continue;
            }
            section = low;
            skippingSection = false;
            if (!sectionCase.count(section)) sectionCase[section] = std::string(raw.cbegin(), raw.cend());
            sections[section];
            present[section];
            continue;
        }
        if (section.empty()) {
            if (skippingSection) continue;
            if (strict) throw std::runtime_error("config.ini: key outside any section on line " + std::to_string(lineNumber));
            note("config.ini: line " + std::to_string(lineNumber) + ": key outside any section skipped");
            continue;
        }
        auto eq = cleaned.find('=');
        if (eq == std::string::npos) {
            if (strict) throw std::runtime_error("config.ini: invalid syntax on line " + std::to_string(lineNumber));
            note("config.ini: line " + std::to_string(lineNumber) + ": entry without '=' skipped");
            continue;
        }
        auto key = lower(trim(cleaned.substr(0, eq)));
        if (key.empty()) {
            if (strict) throw std::runtime_error("config.ini: invalid syntax on line " + std::to_string(lineNumber));
            note("config.ini: line " + std::to_string(lineNumber) + ": empty key skipped");
            continue;
        }
        if (present[section].count(key)) {
            if (strict) throw std::runtime_error("config.ini: duplicate key " + section + "." + key);
            note("config.ini: line " + std::to_string(lineNumber) + ": duplicate key " + section + "." + key + " skipped");
            continue;
        }
        present[section].insert(key);
        sections[section].values[key] = trim(cleaned.substr(eq + 1));
    }

    // In tolerant mode compare the keys that were actually present with the
    // current schema so missing or obsolete entries trigger a rewrite.
    if (!strict) {
        auto checkSchema = [&](const std::string& sec, const std::vector<std::string>& known) {
            auto found = present.find(sec);
            if (found == present.end()) {
                result.needsRewrite = true;
                result.warnings.push_back("config.ini: missing section [" + sec + "]; using defaults");
                return;
            }
            for (const auto& key : found->second) {
                if (std::find(known.begin(), known.end(), key) == known.end()) {
                    result.warnings.push_back("config.ini: [" + sectionCase[sec] + "] unused or obsolete key " + key + " removed");
                    result.needsRewrite = true;
                }
            }
            for (const auto& key : known) {
                if (!found->second.count(key)) {
                    result.warnings.push_back("config.ini: [" + sectionCase[sec] + "] missing " + key + "; using default");
                    result.needsRewrite = true;
                }
            }
        };
        checkSchema("http", httpConfigKeys());
        for (const auto& [sec, values] : present) {
            if (sec == "http") continue;
            checkSchema(sec, accountConfigKeys());
        }
    }

    auto valueOf = [&](const std::string& sec, const std::string& key) -> const std::string* {
        auto found = sections.find(sec);
        if (found == sections.end()) return nullptr;
        auto value = found->second.values.find(key);
        return value == found->second.values.end() ? nullptr : &value->second;
    };
    auto readNumber = [&](const std::string& sec, const std::string& label, const std::string& key, int fallback, int minimum, int maximum) -> int {
        const auto* raw = valueOf(sec, key);
        if (!raw) return fallback;
        bool digits = !raw->empty() && raw->find_first_not_of("0123456789") == std::string::npos;
        unsigned long n = 0;
        bool tooLarge = false;
        if (digits) {
            try { n = std::stoul(*raw); } catch (...) { tooLarge = true; }
        }
        if (!digits || tooLarge || n < static_cast<unsigned long>(minimum) || n > static_cast<unsigned long>(maximum)) {
            if (strict) {
                if (!digits) throw std::runtime_error("config.ini: " + label + "." + key + " must be an integer");
                if (tooLarge) throw std::runtime_error("config.ini: " + label + "." + key + " is too large");
                throw std::runtime_error("config.ini: " + label + "." + key + " must be " + std::to_string(minimum) + ".." + std::to_string(maximum));
            }
            result.warnings.push_back("config.ini: [" + sectionCase[sec] + "] " + key + " is invalid; using default " + std::to_string(fallback));
            result.needsRewrite = true;
            return fallback;
        }
        return static_cast<int>(n);
    };
    auto readBool = [&](const std::string& sec, const std::string& key, bool fallback) -> bool {
        const auto* raw = valueOf(sec, key);
        if (!raw) return fallback;
        auto value = lower(*raw);
        if (value == "true" || value == "1") return true;
        if (value == "false" || value == "0") return false;
        if (strict) throw std::runtime_error("config.ini: " + sec + "." + key + " must be true or false");
        result.warnings.push_back("config.ini: [" + sectionCase[sec] + "] " + key + " must be true or false; using default " + (fallback ? "true" : "false"));
        result.needsRewrite = true;
        return fallback;
    };
    auto readString = [&](const std::string& sec, const std::string& key, const std::string& fallback) -> std::string {
        const auto* raw = valueOf(sec, key);
        return raw ? *raw : fallback;
    };
    auto fallbackString = [&](const std::string& sec, const std::string& key, const std::string&, const std::string& fallback, const std::string& reason) -> std::string {
        if (strict) throw std::runtime_error("config.ini: " + reason);
        result.warnings.push_back("config.ini: [" + sectionCase[sec] + "] " + key + " is invalid; using default" +
                                  (fallback.empty() ? std::string(" (empty)") : " " + fallback));
        result.needsRewrite = true;
        return fallback;
    };

    AppConfig app;
    app.httpPort = readNumber("http", "http", "port", 8080, 1, 65535);
    app.openBrowser = readBool("http", "open_browser", true);
    app.allowRemote = readBool("http", "allow_remote", false);
    app.accessPassword = readString("http", "access_password", "");
    if (app.accessPassword.find_first_of("\r\n") != std::string::npos)
        app.accessPassword = fallbackString("http", "access_password", app.accessPassword, "", "invalid http.access_password");
    app.bindAddress = readString("http", "bind", "0.0.0.0");
    if (app.bindAddress.empty() || app.bindAddress.find_first_not_of("0123456789abcdefABCDEF.:") != std::string::npos)
        app.bindAddress = fallbackString("http", "bind", app.bindAddress, "0.0.0.0", "http.bind must be an IP address such as 0.0.0.0");
    // Exposing the mailbox beyond this computer requires an access password.
    if (app.allowRemote && app.accessPassword.empty()) {
        if (strict) throw std::runtime_error("config.ini: http.allow_remote = true requires http.access_password");
        result.warnings.push_back("config.ini: http.allow_remote = true requires http.access_password; using allow_remote = false");
        app.allowRemote = false;
        result.needsRewrite = true;
    }

    for (const auto& [key, values] : sections) {
        if (key == "http") continue;
        if (key != "imap" && !accountSectionName(key)) continue;
        Config c;
        c.section = sectionCase[key];
        c.name = displayNameForSection(c.section);
        c.server = readString(key, "server", "");
        if (!c.server.empty() && c.server.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:[]_") != std::string::npos)
            c.server = fallbackString(key, "server", c.server, "", "server must be a hostname or IP address, without a URL scheme or path");
        c.username = readString(key, "username", "");
        if (c.username.find(':') != std::string::npos || c.username.find_first_of("\r\n") != std::string::npos)
            c.username = fallbackString(key, "username", c.username, "", "invalid " + c.section + ".username");
        c.password = readString(key, "password", "");
        c.security = lower(readString(key, "security", "ssl"));
        if (c.security != "ssl" && c.security != "starttls" && c.security != "none") {
            const auto* rawSecurity = valueOf(key, "security");
            if (rawSecurity) c.security = fallbackString(key, "security", *rawSecurity, "ssl", "security must be ssl, starttls, or none");
        }
        auto sectionProtocol = protocolForSection(c.section);
        auto rawProtocol = trim(readString(key, "protocol", ""));
        c.protocol = lower(rawProtocol.empty() ? sectionProtocol : rawProtocol);
        if (c.protocol != "imap" && c.protocol != "pop3")
            c.protocol = fallbackString(key, "protocol", rawProtocol, sectionProtocol, "protocol must be imap or pop3");
        int defaultPort = c.protocol == "pop3" ? (c.security == "ssl" ? 995 : 110) : (c.security == "ssl" ? 993 : 143);
        c.imapPort = readNumber(key, c.section, "port", defaultPort, 1, 65535);
        c.refreshSeconds = readNumber(key, c.section, "refresh_interval", 30, 1, 86400);
        c.maxMessageMb = readNumber(key, c.section, "max_message_mb", 20, 1, 100);
        c.maxAttachmentMb = readNumber(key, c.section, "max_attachment_mb", 50, 1, 2048);
        c.timeoutSeconds = readNumber(key, c.section, "timeout", 30, 5, 300);
        c.mailbox = readString(key, "mailbox", "INBOX");
        if (c.mailbox.empty() || c.mailbox.find_first_of(std::string("\r\n\0", 3)) != std::string::npos) {
            if (strict && c.mailbox.empty()) throw std::runtime_error("config.ini: " + c.section + ".mailbox cannot be empty");
            c.mailbox = fallbackString(key, "mailbox", c.mailbox, "INBOX", "invalid " + c.section + ".mailbox");
        }
        c.proxy = readString(key, "proxy", "");
        if (c.proxy.find_first_of("\r\n") != std::string::npos || c.proxy.find('\0') != std::string::npos)
            c.proxy = fallbackString(key, "proxy", c.proxy, "", "invalid " + c.section + ".proxy");
        c.loadRemoteImages = readBool(key, "load_remote_images", false);
        c.idle = readBool(key, "idle", false);
        // POP3 has no push/poll flag of its own: new mail is fetched on the refresh interval.
        if (c.protocol == "pop3") c.idle = false;
        c.highFidelity = readBool(key, "high_fidelity", false);
        app.accounts.push_back(std::move(c));
    }
    // Keep the default [imap] account first so existing single-account setups behave identically.
    std::stable_sort(app.accounts.begin(), app.accounts.end(), [](const Config& a, const Config& b) {
        return (lower(a.section) == "imap") > (lower(b.section) == "imap");
    });
    result.app = std::move(app);
    return result;
}

// Strict parser used by the settings view: invalid values throw without touching config.ini.
inline AppConfig parseConfigText(std::string text) {
    return parseConfigDetailed(std::move(text), true).app;
}

inline std::string renderConfigText(const AppConfig& app) {
    auto flag = [](bool value) { return value ? "true" : "false"; };
    std::ostringstream out;
    out << "; Save this file as UTF-8. Values are not quoted; # and ; inside values are literal.\n"
           "; Changes saved in the settings view take effect immediately; restart the program after editing this file manually.\n"
           "; Lines starting with ; or # are comments.\n\n"
           "[http]\n"
           "; Web port for the local page.\n"
           "port = " << app.httpPort << "\n"
           "; Allow phones and other devices on the same network to open the page;\n"
           "; false (default) listens on 127.0.0.1 only.\n"
           "; Remote access requires access_password; traffic is plain HTTP, so use only trusted networks.\n"
           "allow_remote = " << flag(app.allowRemote) << "\n"
           "; Login password for remote access; required when allow_remote = true.\n"
           "access_password = " << app.accessPassword << "\n"
           "; IP address to listen on when allow_remote = true; 0.0.0.0 listens on all interfaces.\n"
           "bind = " << app.bindAddress << "\n"
           "; Open the default browser automatically on startup.\n"
           "open_browser = " << flag(app.openBrowser) << "\n";
    for (const auto& c : app.accounts) {
        bool pop3 = c.protocol == "pop3";
        out << "\n[" << c.section << "]\n"
               "; Protocol for this account: imap or pop3. Sections named [pop3] / [pop3.Name]\n"
               "; default to pop3 when this key is omitted.\n"
               "protocol = " << c.protocol << "\n"
               "; Hostname only, for example imap.qq.com or imap.163.com (POP3: pop3.qq.com)\n"
               "server = " << c.server << "\n"
               "; IMAP: 993 with ssl, 143 with starttls. POP3: 995 with ssl, 110 with starttls.\n"
               "port = " << c.imapPort << "\n"
               "username = " << c.username << "\n"
               "; Use the IMAP/POP3 authorization/app password supplied by your mailbox provider.\n"
               "password = " << c.password << "\n"
               "; ssl = implicit TLS (IMAP 993, POP3 995); starttls = required STARTTLS (IMAP 143, POP3 110); none = plain.\n"
               "security = " << c.security << "\n"
               "; Optional proxy: empty uses http_proxy/https_proxy/ALL_PROXY environment variables;\n"
               "; set a URL such as http://127.0.0.1:7890, or `none` to disable proxying. Local addresses bypass the proxy.\n"
               "proxy = " << c.proxy << "\n"
               "; Mailbox folder to read first, usually INBOX; non-ASCII names use the IMAP folder name. Ignored by POP3.\n"
               "mailbox = " << c.mailbox << "\n"
               "; Minimum refresh interval in seconds (1-86400).\n"
               "refresh_interval = " << c.refreshSeconds << "\n"
               "max_message_mb = " << c.maxMessageMb << "\n"
               "; Attachment download limit per file; attachments do not count toward max_message_mb.\n"
               "max_attachment_mb = " << c.maxAttachmentMb << "\n"
               "timeout = " << c.timeoutSeconds << "\n"
               "; HTML mode blocks remote images by default; set true for this account to load them directly.\n"
               "load_remote_images = " << flag(c.loadRemoteImages) << "\n"
               "; High-fidelity HTML mode (default false): keep external CSS, web fonts, inline SVG and Outlook VML/comments.\n"
               "high_fidelity = " << flag(c.highFidelity) << "\n"
               "; Real-time new-mail push via IMAP IDLE (default false; needs server IDLE support, falls back to polling). Ignored by POP3.\n"
               "idle = " << flag(pop3 ? false : c.idle) << "\n";
    }
    return out.str();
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
    // A UTF-8 BOM would hide the first section header from the line scanner.
    std::string source = starts(original, "\xEF\xBB\xBF") ? original.substr(3) : original;
    auto newline = source.find("\r\n") != std::string::npos ? std::string("\r\n") : std::string("\n");
    std::vector<std::string> lines;
    for (std::size_t start = 0; start < source.size();) {
        auto end = source.find('\n', start);
        if (end == std::string::npos) {
            lines.push_back(source.substr(start));
            break;
        }
        auto line = source.substr(start, end - start);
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

// Loads config.ini, first writing the commented default template when the file
// does not exist yet. On startup the file is checked against the current schema:
// missing, invalid, duplicated or obsolete entries fall back to defaults and the
// file is rewritten in the latest template format. A fully valid file is left
// untouched; if rewriting fails the repaired in-memory config is still used.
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
    auto text = readFile(path);
    auto result = parseConfigDetailed(text, false);
    for (const auto& warning : result.warnings) log("WARN", warning);
    if (result.needsRewrite) {
        try {
            writeConfigText(path, renderConfigText(result.app));
            log("INFO", "Config normalized and rewritten: " + path.u8string());
        } catch (const std::exception& e) {
            log("WARN", std::string("Cannot rewrite normalized config: ") + e.what() + "; continuing with repaired in-memory settings");
        }
    }
    return result.app;
}
}
