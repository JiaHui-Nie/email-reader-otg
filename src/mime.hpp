#pragma once
#include "common.hpp"
#ifndef _WIN32
#include <cerrno>
#include <iconv.h>
#endif

namespace mailapp {
using Headers = std::map<std::string, std::string>;

inline std::pair<std::string, std::string> splitMessage(const std::string& raw) {
    auto end = raw.find("\r\n\r\n");
    if (end != std::string::npos) return {raw.substr(0, end), raw.substr(end + 4)};
    end = raw.find("\n\n");
    if (end != std::string::npos) return {raw.substr(0, end), raw.substr(end + 2)};
    return {raw, ""};
}
inline Headers parseHeaders(const std::string& raw) {
    Headers headers;
    std::istringstream in(raw);
    std::string line, current;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        if ((line[0] == ' ' || line[0] == '\t') && !current.empty()) {
            headers[current] += " " + trim(line);
        } else {
            auto colon = line.find(':');
            if (colon == std::string::npos) { current.clear(); continue; }
            current = lower(trim(line.substr(0, colon)));
            auto value = trim(line.substr(colon + 1));
            if (headers.count(current)) headers[current] += ", " + value;
            else headers[current] = value;
        }
    }
    return headers;
}
inline std::string header(const Headers& h, const std::string& key) {
    auto it = h.find(key);
    return it == h.end() ? "" : it->second;
}
inline int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
inline std::string decodeQuotedPrintable(const std::string& s, bool encodedWord = false) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (encodedWord && s[i] == '_') { out += ' '; continue; }
        if (s[i] == '=') {
            if (!encodedWord && i + 1 < s.size() && s[i + 1] == '\n') { ++i; continue; }
            if (!encodedWord && i + 2 < s.size() && s.substr(i + 1, 2) == "\r\n") { i += 2; continue; }
            if (i + 2 < s.size() && hexDigit(s[i + 1]) >= 0 && hexDigit(s[i + 2]) >= 0) {
                out += static_cast<char>((hexDigit(s[i + 1]) << 4) | hexDigit(s[i + 2]));
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}
inline std::string decodeBase64(const std::string& s) {
    static const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    unsigned accumulator = 0;
    int bits = 0;
    for (unsigned char c : s) {
        if (c == '=') break;
        auto n = alphabet.find(c);
        if (n == std::string::npos) continue;
        accumulator = (accumulator << 6) | static_cast<unsigned>(n);
        bits += 6;
        if (bits >= 8) { bits -= 8; out += static_cast<char>((accumulator >> bits) & 0xff); }
    }
    return out;
}
inline std::string encodeBase64(const std::string& bytes) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        auto a = static_cast<unsigned char>(bytes[i]);
        auto b = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0;
        auto c = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0;
        out += alphabet[a >> 2];
        out += alphabet[((a & 3) << 4) | (b >> 4)];
        out += i + 1 < bytes.size() ? alphabet[((b & 15) << 2) | (c >> 6)] : '=';
        out += i + 2 < bytes.size() ? alphabet[c & 63] : '=';
    }
    return out;
}
inline std::string toUtf8(const std::string& bytes, std::string charset) {
    if (bytes.empty()) return "";
    charset = lower(trim(charset));
    // Legacy GB2312 labels vary between clients; iconv on Linux/macOS only knows "gbk".
    if (charset == "gb2312" || charset == "gb_2312-80" || charset == "csgb2312" ||
        charset == "eucgb2312_cn" || charset == "euc-cn" || charset == "euccn") charset = "gbk";
#ifdef _WIN32
    UINT codepage = CP_UTF8;
    static const std::map<std::string, UINT> pages = {
        {"utf-8", CP_UTF8}, {"utf8", CP_UTF8}, {"us-ascii", 20127}, {"ascii", 20127},
        {"gb18030", 54936}, {"gbk", 936}, {"gb2312", 936}, {"gb_2312-80", 936},
        {"big5", 950}, {"shift_jis", 932}, {"shift-jis", 932}, {"iso-2022-jp", 50220},
        {"euc-jp", 51932}, {"euc-kr", 51949}, {"koi8-r", 20866}, {"latin1", 28591},
        {"iso-8859-1", 28591}, {"iso-8859-2", 28592}, {"iso-8859-15", 28605},
        {"windows-1250", 1250}, {"windows-1251", 1251}, {"windows-1252", 1252},
        {"windows-1253", 1253}, {"windows-1254", 1254}, {"windows-1255", 1255},
        {"windows-1256", 1256}, {"windows-1257", 1257}, {"windows-1258", 1258}
    };
    auto it = pages.find(charset);
    if (it != pages.end()) codepage = it->second;
    if (charset == "utf-16" || charset == "utf-16le" || charset == "utf-16be") {
        bool big = charset == "utf-16be";
        std::size_t offset = 0;
        if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xfe && static_cast<unsigned char>(bytes[1]) == 0xff) { big = true; offset = 2; }
        else if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xff && static_cast<unsigned char>(bytes[1]) == 0xfe) { big = false; offset = 2; }
        std::wstring wide;
        for (std::size_t i = offset; i + 1 < bytes.size(); i += 2) {
            auto a = static_cast<unsigned char>(bytes[i]), b = static_cast<unsigned char>(bytes[i + 1]);
            wide += static_cast<wchar_t>(big ? (a << 8) | b : (b << 8) | a);
        }
        auto size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
        std::string out(size, '\0');
        if (size) WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), size, nullptr, nullptr);
        return out;
    }
    auto flags = codepage == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    auto count = MultiByteToWideChar(codepage, flags, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (!count && codepage == CP_UTF8) {
        // A single invalid UTF-8 byte must not send an otherwise valid UTF-8
        // message through the local ANSI page, which garbles all non-ASCII text.
        // Without MB_ERR_INVALID_CHARS, MultiByteToWideChar replaces bad bytes with U+FFFD.
        count = MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    }
    if (!count) {
        // Missing/incorrect MIME charsets occur in older messages; preserve them using the local ANSI page.
        codepage = CP_ACP;
        count = MultiByteToWideChar(codepage, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    }
    if (!count) return bytes;
    std::wstring wide(count, L'\0');
    MultiByteToWideChar(codepage, 0, bytes.data(), static_cast<int>(bytes.size()), wide.data(), count);
    auto size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), count, nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    if (size) WideCharToMultiByte(CP_UTF8, 0, wide.data(), count, out.data(), size, nullptr, nullptr);
    if (starts(out, "\xEF\xBB\xBF")) out.erase(0, 3);
    return out;
#else
    if (charset.empty() || charset == "utf8") charset = "utf-8";
    auto converter = iconv_open("UTF-8", charset.c_str());
    if (converter == reinterpret_cast<iconv_t>(-1)) return bytes;
    struct ConverterGuard { iconv_t value; ~ConverterGuard() { iconv_close(value); } } guard{converter};
    std::string out;
    auto input = const_cast<char*>(bytes.data());
    auto remaining = bytes.size();
    while (remaining) {
        char buffer[4096];
        auto output = buffer;
        std::size_t available = sizeof(buffer);
        auto result = iconv(converter, &input, &remaining, &output, &available);
        out.append(buffer, sizeof(buffer) - available);
        if (result != static_cast<std::size_t>(-1)) continue;
        if (errno == E2BIG) continue;
        // Preserve readable text around malformed or incomplete characters.
        out += "\xEF\xBF\xBD";
        if (errno == EINVAL) break;
        ++input;
        --remaining;
        iconv(converter, nullptr, nullptr, nullptr, nullptr);
    }
    if (starts(out, "\xEF\xBB\xBF")) out.erase(0, 3);
    return out;
#endif
}
inline std::string decodeHeader(const std::string& value) {
    static const std::regex word(R"(=\?([^?]+)\?([bBqQ])\?([^?]*)\?=)");
    std::string out;
    std::size_t end = 0;
    bool previousEncoded = false;
    for (std::sregex_iterator i(value.begin(), value.end(), word), last; i != last; ++i) {
        auto gap = value.substr(end, static_cast<std::size_t>(i->position()) - end);
        if (!previousEncoded || !trim(gap).empty()) out += toUtf8(gap, "utf-8");
        auto decoded = lower((*i)[2].str()) == "b" ? decodeBase64((*i)[3].str()) : decodeQuotedPrintable((*i)[3].str(), true);
        out += toUtf8(decoded, (*i)[1].str());
        end = static_cast<std::size_t>(i->position() + i->length());
        previousEncoded = true;
    }
    return out + toUtf8(value.substr(end), "utf-8");
}
inline std::vector<std::pair<std::string, std::string>> parseParameters(const std::string& value) {
    std::vector<std::pair<std::string, std::string>> result;
    auto pos = value.find(';');
    while (pos != std::string::npos && pos < value.size()) {
        ++pos;
        while (pos < value.size() && (value[pos] == ' ' || value[pos] == '\t')) ++pos;
        auto eq = value.find('=', pos);
        if (eq == std::string::npos) break;
        auto name = lower(trim(value.substr(pos, eq - pos)));
        if (name.empty() || name.find_first_of(";\r\n") != std::string::npos) { pos = value.find(';', pos); continue; }
        pos = eq + 1;
        while (pos < value.size() && (value[pos] == ' ' || value[pos] == '\t')) ++pos;
        std::string val;
        if (pos < value.size() && value[pos] == '"') {
            ++pos;
            while (pos < value.size() && value[pos] != '"') {
                if (value[pos] == '\\' && pos + 1 < value.size()) { val += value[++pos]; ++pos; }
                else val += value[pos++];
            }
            if (pos < value.size()) ++pos;
            pos = value.find(';', pos);
        } else {
            auto next = value.find(';', pos);
            val = trim(value.substr(pos, next == std::string::npos ? std::string::npos : next - pos));
            pos = next;
        }
        result.emplace_back(std::move(name), std::move(val));
    }
    return result;
}
inline std::string percentDecode(const std::string& s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && hexDigit(s[i + 1]) >= 0 && hexDigit(s[i + 2]) >= 0) {
            out += static_cast<char>((hexDigit(s[i + 1]) << 4) | hexDigit(s[i + 2]));
            i += 2;
        } else out += s[i];
    }
    return out;
}
inline std::string decodeRfc2231(const std::string& value) {
    auto first = value.find('\''), second = first == std::string::npos ? std::string::npos : value.find('\'', first + 1);
    if (second == std::string::npos) return percentDecode(value);
    auto charset = value.substr(0, first);
    if (charset.empty()) charset = "utf-8";
    return toUtf8(percentDecode(value.substr(second + 1)), charset);
}
inline std::string mimeParameter(const std::string& value, const std::string& key) {
    auto params = parseParameters(value);
    auto wanted = lower(key);
    std::map<int, std::pair<std::string, bool>> segments;
    std::string extended, plain;
    for (const auto& [name, val] : params) {
        if (name == wanted) plain = val;
        else if (name == wanted + "*") extended = val;
        else if (starts(name, wanted + "*")) {
            auto rest = name.substr(wanted.size() + 1);
            bool encoded = !rest.empty() && rest.back() == '*';
            if (encoded) rest.pop_back();
            if (rest.empty() || rest.find_first_not_of("0123456789") != std::string::npos) continue;
            int index = 0;
            try { index = std::stoi(rest); } catch (...) { continue; }
            segments[index] = {val, encoded};
        }
    }
    // RFC 2231: extended single value or numbered continuations take precedence over plain fallback.
    if (!extended.empty()) return decodeRfc2231(extended);
    if (!segments.empty()) {
        std::string charset = "utf-8", combined;
        bool firstSegment = true;
        for (const auto& [index, item] : segments) {
            auto v = item.first;
            if (item.second && firstSegment) {
                auto q1 = v.find('\''), q2 = q1 == std::string::npos ? std::string::npos : v.find('\'', q1 + 1);
                if (q2 != std::string::npos) { charset = v.substr(0, q1); v = v.substr(q2 + 1); }
            }
            combined += item.second ? percentDecode(v) : v;
            firstSegment = false;
        }
        return toUtf8(combined, charset.empty() ? "utf-8" : charset);
    }
    return plain;
}
struct InlineImage {
    std::string contentId, location, dataUrl;
};
struct MessageBody {
    std::string text, html;
    std::vector<std::string> attachments;
    std::vector<InlineImage> images;
};
// One MIME part described by IMAP BODYSTRUCTURE; section is the IMAP part number ("1", "1.2", ...).
struct MimePart {
    std::string section, mediaType, charset, encoding, disposition, filename, contentId, location;
    std::uint64_t size = 0;
    bool attachment = false, inlineImage = false, bodyText = false;
};
inline std::string decodeTransferEncoding(std::string data, const std::string& encoding) {
    if (encoding == "base64") return decodeBase64(data);
    if (encoding == "quoted-printable") return decodeQuotedPrintable(data);
    return data;
}
inline bool isInlineImageType(const std::string& media) {
    static const std::set<std::string> types = {
        "image/png", "image/jpeg", "image/jpg", "image/gif", "image/webp", "image/bmp",
        "image/avif", "image/x-icon", "image/vnd.microsoft.icon"
    };
    return types.count(media) != 0;
}
// Shared leaf classification for IMAP BODYSTRUCTURE and locally parsed MIME.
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
inline void buildMessageBody(const std::vector<MimePart>& parts, const std::map<std::string, std::string>& literals, MessageBody& result) {
    for (const auto& part : parts) {
        if (!part.bodyText && !part.inlineImage) continue;
        auto it = literals.find(part.section);
        if (it == literals.end()) continue;
        auto bytes = decodeTransferEncoding(it->second, part.encoding);
        if (part.inlineImage) {
            auto media = part.mediaType == "image/jpg" ? std::string("image/jpeg") : part.mediaType;
            result.images.push_back({part.contentId, part.location, "data:" + media + ";base64," + encodeBase64(bytes)});
            continue;
        }
        auto decoded = toUtf8(bytes, part.charset);
        auto& target = part.mediaType == "text/html" ? result.html : result.text;
        if (!target.empty()) target += "\n\n";
        target += decoded;
    }
}
inline void extractMime(const std::string& raw, MessageBody& result, int depth = 0) {
    if (depth > 20) return;
    auto [head, body] = splitMessage(raw);
    auto headers = parseHeaders(head);
    auto type = header(headers, "content-type");
    auto media = lower(trim(type.substr(0, type.find(';'))));
    auto disposition = header(headers, "content-disposition");
    auto filename = mimeParameter(disposition, "filename");
    if (filename.empty()) filename = mimeParameter(type, "name");
    auto contentId = trim(header(headers, "content-id"));
    if (contentId.size() >= 2 && contentId.front() == '<' && contentId.back() == '>')
        contentId = contentId.substr(1, contentId.size() - 2);
    auto location = trim(header(headers, "content-location"));
    if (media == "image/jpg") media = "image/jpeg";
    static const std::set<std::string> imageTypes = {
        "image/png", "image/jpeg", "image/gif", "image/webp", "image/bmp", "image/avif", "image/x-icon", "image/vnd.microsoft.icon"
    };
    auto inlineImage = imageTypes.count(media) && (!contentId.empty() || !location.empty());
    auto attachment = starts(lower(trim(disposition)), "attachment");
    if (attachment || (!inlineImage && !filename.empty() && !starts(media, "multipart/"))) {
        result.attachments.push_back(filename.empty() ? "attachment" : decodeHeader(filename));
        if (!inlineImage) return;
    }
    if (starts(media, "multipart/")) {
        auto boundary = mimeParameter(type, "boundary");
        if (boundary.empty()) return;
        std::size_t pos = 0, partStart = std::string::npos;
        while (pos < body.size()) {
            auto lineStart = pos;
            auto lineEnd = body.find('\n', pos);
            if (lineEnd == std::string::npos) lineEnd = body.size();
            auto marker = body.substr(pos, lineEnd - pos);
            pos = std::min(body.size(), lineEnd + 1);
            if (!marker.empty() && marker.back() == '\r') marker.pop_back();
            while (!marker.empty() && (marker.back() == ' ' || marker.back() == '\t')) marker.pop_back();
            if (marker == "--" + boundary || marker == "--" + boundary + "--") {
                if (partStart != std::string::npos) {
                    auto partEnd = lineStart;
                    // The CRLF before a boundary belongs to the delimiter, not the binary part.
                    if (partEnd > partStart && body[partEnd - 1] == '\n') --partEnd;
                    if (partEnd > partStart && body[partEnd - 1] == '\r') --partEnd;
                    extractMime(body.substr(partStart, partEnd - partStart), result, depth + 1);
                }
                partStart = marker == "--" + boundary + "--" ? std::string::npos : pos;
                if (partStart == std::string::npos) break;
            }
        }
        if (partStart != std::string::npos && partStart < body.size()) extractMime(body.substr(partStart), result, depth + 1);
        return;
    }
    auto encoding = lower(trim(header(headers, "content-transfer-encoding")));
    if (encoding == "base64") body = decodeBase64(body);
    else if (encoding == "quoted-printable") body = decodeQuotedPrintable(body);
    if (inlineImage) {
        result.images.push_back({std::move(contentId), std::move(location), "data:" + media + ";base64," + encodeBase64(body)});
        return;
    }
    if (media == "message/rfc822") { extractMime(body, result, depth + 1); return; }
    if (media.empty() || media == "text/plain" || media == "text/html") {
        auto decoded = toUtf8(body, mimeParameter(type, "charset"));
        auto& target = media == "text/html" ? result.html : result.text;
        if (!target.empty()) target += "\n\n";
        target += decoded;
    }
}

// Local MIME tree used by protocols without server-side BODYSTRUCTURE (POP3):
// parts are numbered like IMAP sections ("1", "1.2", ...) and literals hold
// each leaf's body exactly as transmitted (transfer encoding still applied),
// so the IMAP reader pipeline can consume both the same way.
struct ParsedMime {
    std::string header;                              // top-level header block
    std::vector<MimePart> parts;
    std::map<std::string, std::string> literals;     // section -> raw body
};

inline void collectMimeParts(const std::string& raw, const std::string& prefix, ParsedMime& out, int depth = 0) {
    if (depth > 20) return;
    auto [head, body] = splitMessage(raw);
    // Lambdas cannot capture structured bindings before C++20, so keep a plain reference.
    const std::string& bodyRef = body;
    auto headers = parseHeaders(head);
    auto type = header(headers, "content-type");
    auto media = lower(trim(type.substr(0, type.find(';'))));
    if (starts(media, "multipart/")) {
        auto boundary = mimeParameter(type, "boundary");
        if (boundary.empty()) return;
        auto emit = [&](std::size_t from, std::size_t to, int index) {
            auto section = prefix.empty() ? std::to_string(index) : prefix + "." + std::to_string(index);
            collectMimeParts(bodyRef.substr(from, to - from), section, out, depth + 1);
        };
        std::size_t pos = 0, partStart = std::string::npos;
        int index = 0;
        while (pos < body.size()) {
            auto lineStart = pos;
            auto lineEnd = body.find('\n', pos);
            if (lineEnd == std::string::npos) lineEnd = body.size();
            auto marker = body.substr(pos, lineEnd - pos);
            pos = std::min(body.size(), lineEnd + 1);
            if (!marker.empty() && marker.back() == '\r') marker.pop_back();
            while (!marker.empty() && (marker.back() == ' ' || marker.back() == '\t')) marker.pop_back();
            if (marker == "--" + boundary || marker == "--" + boundary + "--") {
                if (partStart != std::string::npos) {
                    auto partEnd = lineStart;
                    // The CRLF before a boundary belongs to the delimiter, not the binary part.
                    if (partEnd > partStart && body[partEnd - 1] == '\n') --partEnd;
                    if (partEnd > partStart && body[partEnd - 1] == '\r') --partEnd;
                    emit(partStart, partEnd, ++index);
                }
                if (marker == "--" + boundary + "--") { partStart = std::string::npos; break; }
                partStart = pos;
            }
        }
        if (partStart != std::string::npos && partStart < body.size()) emit(partStart, body.size(), ++index);
        return;
    }
    MimePart part;
    part.section = prefix.empty() ? "1" : prefix;
    part.mediaType = media.empty() ? "text/plain" : media;
    auto disposition = header(headers, "content-disposition");
    part.disposition = lower(trim(disposition.substr(0, disposition.find(';'))));
    part.filename = decodeHeader(mimeParameter(disposition, "filename"));
    if (part.filename.empty()) part.filename = decodeHeader(mimeParameter(type, "name"));
    auto contentId = trim(header(headers, "content-id"));
    if (contentId.size() >= 2 && contentId.front() == '<' && contentId.back() == '>')
        contentId = contentId.substr(1, contentId.size() - 2);
    part.contentId = contentId;
    part.location = trim(header(headers, "content-location"));
    part.charset = lower(trim(mimeParameter(type, "charset")));
    part.encoding = lower(trim(header(headers, "content-transfer-encoding")));
    if (part.encoding.empty()) part.encoding = "7bit";
    part.size = body.size();
    classifyMimePart(part);
    out.literals[part.section] = body;
    out.parts.push_back(std::move(part));
}

inline ParsedMime parseMimeTree(const std::string& raw) {
    ParsedMime result;
    result.header = splitMessage(raw).first;
    collectMimeParts(raw, "", result);
    return result;
}
}
