#pragma once
#include "common.hpp"

namespace mailapp {
struct Config {
    std::string server, username, password, proxy;
    std::string security = "ssl", mailbox = "INBOX";
    int imapPort = 993, httpPort = 8080, refreshSeconds = 30;
    int maxMessages = 50, maxMessageMb = 20, timeoutSeconds = 30;
    bool openBrowser = true;
    bool ready() const { return !server.empty() && !username.empty() && !password.empty(); }
};

inline Config loadConfig(const fs::path& path) {
    auto text = readFile(path);
    if (text.find('\0') != std::string::npos) throw std::runtime_error("config.ini: NUL bytes are not allowed");
    if (starts(text, "\xEF\xBB\xBF")) text.erase(0, 3);
    std::map<std::string, std::string> values;
    std::istringstream in(text);
    std::string line, section;
    int lineNumber = 0;
    while (std::getline(in, line)) {
        ++lineNumber;
        auto cleaned = trim(line);
        if (cleaned.empty() || cleaned[0] == ';' || cleaned[0] == '#') continue;
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            section = lower(trim(cleaned.substr(1, cleaned.size() - 2)));
            continue;
        }
        auto eq = cleaned.find('=');
        if (eq == std::string::npos) throw std::runtime_error("config.ini: invalid syntax on line " + std::to_string(lineNumber));
        auto key = section + "." + lower(trim(cleaned.substr(0, eq)));
        if (values.count(key)) throw std::runtime_error("config.ini: duplicate key " + key);
        values[key] = trim(cleaned.substr(eq + 1));
    }
    auto str = [&](const std::string& key, const std::string& fallback) {
        auto it = values.find(key);
        return it == values.end() ? fallback : it->second;
    };
    auto number = [&](const std::string& key, int fallback, int minimum, int maximum) {
        auto value = str(key, std::to_string(fallback));
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
            throw std::runtime_error("config.ini: " + key + " must be an integer");
        unsigned long n;
        try { n = std::stoul(value); } catch (...) { throw std::runtime_error("config.ini: " + key + " is too large"); }
        if (n < static_cast<unsigned>(minimum) || n > static_cast<unsigned>(maximum))
            throw std::runtime_error("config.ini: " + key + " must be " + std::to_string(minimum) + ".." + std::to_string(maximum));
        return static_cast<int>(n);
    };
    Config c;
    c.server = str("imap.server", "");
    c.username = str("imap.username", "");
    c.password = str("imap.password", "");
    c.security = lower(str("imap.security", "ssl"));
    if (c.security != "ssl" && c.security != "starttls" && c.security != "none")
        throw std::runtime_error("config.ini: imap.security must be ssl, starttls, or none");
    c.imapPort = number("imap.port", c.security == "ssl" ? 993 : 143, 1, 65535);
    c.httpPort = number("http.port", 8080, 1, 65535);
    c.refreshSeconds = number("imap.refresh_interval", 30, 1, 86400);
    c.maxMessages = number("imap.max_messages", 50, 1, 200);
    c.maxMessageMb = number("imap.max_message_mb", 20, 1, 100);
    c.timeoutSeconds = number("imap.timeout", 30, 5, 300);
    c.mailbox = str("imap.mailbox", "INBOX");
    c.proxy = str("imap.proxy", "");
    if (c.proxy.find_first_of("\r\n") != std::string::npos || c.proxy.find('\0') != std::string::npos)
        throw std::runtime_error("config.ini: invalid imap.proxy");
    auto boolean = lower(str("http.open_browser", "true"));
    if (boolean != "true" && boolean != "false" && boolean != "1" && boolean != "0")
        throw std::runtime_error("config.ini: http.open_browser must be true or false");
    c.openBrowser = boolean == "true" || boolean == "1";
    if (!c.server.empty() && c.server.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:[]_") != std::string::npos)
        throw std::runtime_error("config.ini: imap.server must be a hostname or IP address, without a URL scheme or path");
    if (c.username.find(':') != std::string::npos || c.username.find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("config.ini: invalid imap.username");
    if (c.mailbox.empty()) throw std::runtime_error("config.ini: imap.mailbox cannot be empty");
    return c;
}
}
