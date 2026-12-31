// ============================================================
// net_core.h — 网络模块核心（纯 C++，忽略语言类型系统）
// 解释器 (net_module.cpp) 与编译运行时 (runtime.cpp) 共享，
// 保证 URL 编解码与 HTTP 在两端语义完全一致。
// HTTP：Windows 使用 WinHTTP；POSIX 使用原生 socket（HTTP/1.1 + chunked +
// 单次重定向），不依赖 libcurl。POSIX 的 https 暂无 TLS 后端，显式报错。
// ============================================================
#ifndef VORTEX_NET_CORE_H
#define VORTEX_NET_CORE_H

#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#else
#include <cctype>
#include <cerrno>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace vortex {

// ---------- URL 百分比编码 / 解码 ----------
inline std::string net_url_encode(const std::string& in) {
    static const char* HEX = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 3);
    for (unsigned char c : in) {
        if (c == '-' || c == '_' || c == '.' || c == '~' ||
            (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9')) {
            out += (char)c;
        } else {
            out += '%';
            out += HEX[(c >> 4) & 0xf];
            out += HEX[c & 0xf];
        }
    }
    return out;
}

inline std::string net_url_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < in.size()) {
            auto hex = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            int hi = hex(in[i + 1]), lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += (char)((hi << 4) | lo);
                i += 2;
            } else
                out += c;
        } else
            out += c;
    }
    return out;
}

#ifdef _WIN32
// ---------- UTF-8 <-> UTF-16 ----------
inline std::wstring net_u8_to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n =
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
inline std::string net_wide_to_u8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0,
                                nullptr, nullptr);
    if (n <= 0) return "";
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr,
                        nullptr);
    return s;
}

// ---------- HTTP：GET/POST，返回响应体 ----------
// 失败时抛出 std::runtime_error。
inline std::string net_http(const std::string& url, const std::string& method,
                            const std::string& body,
                            bool follow_redirects = true) {
    if (url.empty()) throw std::runtime_error("net: empty URL");
    size_t p = url.find("://");
    if (p == std::string::npos)
        throw std::runtime_error("net: bad URL (missing scheme)");
    std::string scheme = url.substr(0, p);
    std::string rest = url.substr(p + 3);
    if (scheme != "http" && scheme != "https")
        throw std::runtime_error("net: unsupported scheme: " + scheme);
    // authority = host[:port]
    size_t slash = rest.find('/');
    std::string authority =
        slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string target =
        slash == std::string::npos ? "/" : rest.substr(slash);  // 含 query
    // 拆分 host 与端口
    std::string host = authority;
    int port = scheme == "https" ? INTERNET_DEFAULT_HTTPS_PORT
                                 : INTERNET_DEFAULT_HTTP_PORT;
    size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(':') == colon) {
        host = authority.substr(0, colon);
        int pr = std::atoi(authority.substr(colon + 1).c_str());
        if (pr > 0) port = pr;
    }

    HINTERNET hSess =
        WinHttpOpen(L"Vortex/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) throw std::runtime_error("net: WinHttpOpen failed");
    LONG status = 0;  // 任一失败就地跳出
    std::string result;
    try {
        HINTERNET hConn = WinHttpConnect(hSess, net_u8_to_wide(host).c_str(),
                                         (INTERNET_PORT)port, 0);
        if (!hConn) throw std::runtime_error("net: WinHttpConnect failed");
        DWORD flags = (scheme == "https") ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(
            hConn, net_u8_to_wide(method).c_str(),
            net_u8_to_wide(target).c_str(), nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hReq) throw std::runtime_error("net: WinHttpOpenRequest failed");
        std::wstring wbody = net_u8_to_wide(body);
        BOOL ok = WinHttpSendRequest(
            hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            wbody.empty() ? WINHTTP_NO_REQUEST_DATA : (void*)wbody.data(),
            wbody.empty() ? 0 : (DWORD)(wbody.size() * sizeof(wchar_t)),
            wbody.empty() ? 0 : (DWORD)(wbody.size() * sizeof(wchar_t)), 0);
        if (!ok) throw std::runtime_error("net: WinHttpSendRequest failed");
        if (!WinHttpReceiveResponse(hReq, nullptr))
            throw std::runtime_error("net: WinHttpReceiveResponse failed");
        // 读取响应标头判断状态
        DWORD size = 0;
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                            WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size,
                            WINHTTP_NO_HEADER_INDEX);
        std::string statusLine;
        if (size > 0) {
            std::vector<wchar_t> hdr(size / sizeof(wchar_t) + 4);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                                    WINHTTP_HEADER_NAME_BY_INDEX, hdr.data(),
                                    &size, WINHTTP_NO_HEADER_INDEX)) {
                statusLine = net_wide_to_u8(std::wstring(hdr.data()));
            }
        }
        LONG code = 0;
        DWORD csz = sizeof(LONG);
        if (WinHttpQueryHeaders(
                hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &code, &csz,
                WINHTTP_NO_HEADER_INDEX)) {
            status = (LONG)code;
        }
        if (follow_redirects && status >= 300 && status < 400) {
            // 跟随 Location
            DWORD lsz = 0;
            WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION,
                                WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &lsz,
                                WINHTTP_NO_HEADER_INDEX);
            if (lsz > 0) {
                std::vector<wchar_t> loc(lsz / sizeof(wchar_t) + 4);
                if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION,
                                        WINHTTP_HEADER_NAME_BY_INDEX,
                                        loc.data(), &lsz,
                                        WINHTTP_NO_HEADER_INDEX)) {
                    std::string newUrl = net_wide_to_u8(
                        std::wstring(loc.data(), lsz / sizeof(wchar_t)));
                    if (!newUrl.empty()) {
                        WinHttpCloseHandle(hReq);
                        WinHttpCloseHandle(hConn);
                        WinHttpCloseHandle(hSess);
                        return net_http(newUrl, method, body, false);
                    }
                }
            }
        }
        // 读取响应体
        std::wstring wchunk;
        std::vector<char> buf(8192);
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) break;
            if (avail == 0) break;
            if (avail > buf.size()) buf.resize(avail);
            DWORD read = 0;
            if (!WinHttpReadData(hReq, buf.data(), avail, &read)) break;
            if (read == 0) break;
            result.append(buf.data(), read);
        }
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
    } catch (...) {
        WinHttpCloseHandle(hSess);
        throw;
    }
    WinHttpCloseHandle(hSess);
    return result;
}
#else   // !_WIN32 — POSIX：原生 socket 实现 HTTP/1.1（无第三方硬依赖）
namespace net_detail {

struct FdGuard {
    int fd = -1;
    explicit FdGuard(int f) : fd(f) {}
    ~FdGuard() {
        if (fd >= 0) ::close(fd);
    }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
};

inline std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

inline std::string trim_ascii(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
}

inline int decode_chunked_body(const std::string& in, std::string& out) {
    size_t pos = 0;
    out.clear();
    while (pos < in.size()) {
        size_t eol = in.find("\r\n", pos);
        size_t eol_len = 2;
        if (eol == std::string::npos) {
            eol = in.find('\n', pos);
            eol_len = 1;
        }
        if (eol == std::string::npos) break;
        std::string size_str = trim_ascii(in.substr(pos, eol - pos));
        size_t semi = size_str.find(';');
        if (semi != std::string::npos) size_str = size_str.substr(0, semi);
        char* endp = nullptr;
        unsigned long chunk = std::strtoul(size_str.c_str(), &endp, 16);
        if (endp == size_str.c_str() || chunk == 0) break;  // 0 = 最后一个 chunk
        pos = eol + eol_len;
        if (pos + chunk > in.size()) {
            // 截断的响应体：返回已读到的部分
            out.append(in, pos, in.size() - pos);
            return 0;
        }
        out.append(in, pos, chunk);
        pos += chunk + eol_len;
    }
    return 0;
}

}  // namespace net_detail

// ---------- HTTP：GET/POST，返回响应体 ----------
// 失败时抛出 std::runtime_error（与 Windows 分支约定一致）。
inline std::string net_http(const std::string& url, const std::string& method,
                            const std::string& body,
                            bool follow_redirects = true) {
    using namespace net_detail;
    if (url.empty()) throw std::runtime_error("net: empty URL");
    size_t p = url.find("://");
    if (p == std::string::npos)
        throw std::runtime_error("net: bad URL (missing scheme)");
    std::string scheme = url.substr(0, p);
    std::string rest = url.substr(p + 3);
    if (scheme != "http" && scheme != "https")
        throw std::runtime_error("net: unsupported scheme: " + scheme);
    if (scheme == "https") {
        throw std::runtime_error(
            "net: https is not supported on POSIX build without TLS backend "
            "(libcurl/OpenSSL not enabled); use http:// or enable libcurl");
    }

    // authority = host[:port]（兼容 [::1]:port），target 含 path 与 query
    size_t slash = rest.find_first_of("/?#");
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string target = "/";
    if (slash != std::string::npos) {
        if (rest[slash] == '/') {
            size_t frag = rest.find('#', slash);
            target = rest.substr(slash, frag == std::string::npos
                                            ? std::string::npos
                                            : frag - slash);
        } else if (rest[slash] == '?') {
            size_t frag = rest.find('#', slash);
            target = "/" + rest.substr(slash, frag == std::string::npos
                                               ? std::string::npos
                                               : frag - slash);
        }
    }
    std::string host;
    std::string port_str = "80";
    int port = 80;
    if (!authority.empty() && authority[0] == '[') {
        size_t rb = authority.find(']');
        if (rb == std::string::npos)
            throw std::runtime_error("net: bad IPv6 host in URL");
        host = authority.substr(1, rb - 1);
        if (rb + 1 < authority.size() && authority[rb + 1] == ':')
            port_str = authority.substr(rb + 2);
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            port_str = authority.substr(colon + 1);
        } else {
            host = authority;
        }
    }
    if (!port_str.empty() && port_str.find_first_not_of("0123456789") ==
                                 std::string::npos) {
        port = std::atoi(port_str.c_str());
    } else {
        throw std::runtime_error("net: invalid port in URL");
    }
    if (port <= 0 || port > 65535)
        throw std::runtime_error("net: invalid port in URL");
    if (host.empty()) throw std::runtime_error("net: empty host in URL");
    std::string port_num = std::to_string(port);

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    int gai = ::getaddrinfo(host.c_str(), port_num.c_str(), &hints, &res);
    if (gai != 0 || !res) {
        if (res) ::freeaddrinfo(res);
        throw std::runtime_error("net: cannot resolve host '" + host +
                                 "': " + ::gai_strerror(gai));
    }

    int fd = -1;
    for (struct addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        int s = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) continue;
        struct timeval tv{};
        tv.tv_sec = 15;
        tv.tv_usec = 0;
        ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (::connect(s, ai->ai_addr, ai->ai_addrlen) == 0) {
            fd = s;
            break;
        }
        ::close(s);
    }
    ::freeaddrinfo(res);
    if (fd < 0)
        throw std::runtime_error("net: connect failed to " + authority);
    FdGuard guard(fd);

    std::string req = method + " " + target + " HTTP/1.1\r\nHost: " +
                      authority + "\r\nUser-Agent: Vortex/1.0\r\n" +
                      "Accept: */*\r\nConnection: close\r\n";
    if (method == "POST" || !body.empty())
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n";
    req += body;

    size_t sent = 0;
    while (sent < req.size()) {
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, flags);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
            throw std::runtime_error("net: send failed to " + authority);
        sent += (size_t)n;
    }

    std::string raw;
    std::vector<char> buf(16384);
    for (;;) {
        ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) break;
        if (n < 0) throw std::runtime_error("net: recv failed from " + authority);
        raw.append(buf.data(), (size_t)n);
    }

    size_t hdr_end = raw.find("\r\n\r\n");
    size_t sep_len = 4;
    if (hdr_end == std::string::npos) {
        hdr_end = raw.find("\n\n");
        sep_len = 2;
    }
    if (hdr_end == std::string::npos)
        throw std::runtime_error("net: malformed HTTP response from " +
                                 authority);

    std::string headers_blob = raw.substr(0, hdr_end);
    std::string payload = raw.substr(hdr_end + sep_len);

    size_t line_end = headers_blob.find("\r\n");
    size_t crlf_len = 2;
    if (line_end == std::string::npos) {
        line_end = headers_blob.find('\n');
        crlf_len = 1;
    }
    if (line_end == std::string::npos) line_end = headers_blob.size();
    std::string status_line = headers_blob.substr(0, line_end);
    size_t sp1 = status_line.find(' ');
    long code = (sp1 != std::string::npos)
                    ? std::strtol(status_line.c_str() + sp1 + 1, nullptr, 10)
                    : 0;
    if (code <= 0)
        throw std::runtime_error("net: malformed HTTP status line from " +
                                 authority);

    std::string location, content_length, transfer_encoding;
    size_t pos = line_end + crlf_len;
    while (pos < headers_blob.size()) {
        size_t next = headers_blob.find('\n', pos);
        if (next == std::string::npos) next = headers_blob.size();
        std::string line = headers_blob.substr(pos, next - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t c = line.find(':');
        if (c != std::string::npos) {
            std::string k = to_lower_ascii(trim_ascii(line.substr(0, c)));
            std::string v = trim_ascii(line.substr(c + 1));
            if (k == "location" && location.empty()) location = v;
            if (k == "content-length" && content_length.empty())
                content_length = v;
            if (k == "transfer-encoding") transfer_encoding = v;
        }
        pos = next + 1;
    }

    if (follow_redirects && code >= 300 && code < 400 && !location.empty()) {
        std::string new_url = location;
        if (location.find("://") == std::string::npos) {
            if (!location.empty() && location[0] == '/') {
                new_url = scheme + "://" + authority + location;
            } else {
                std::string base = target;
                size_t q = base.find('?');
                if (q != std::string::npos) base = base.substr(0, q);
                size_t last_slash = base.rfind('/');
                base = (last_slash == std::string::npos)
                           ? "/"
                           : base.substr(0, last_slash + 1);
                new_url = scheme + "://" + authority + base + location;
            }
        }
        return net_http(new_url, method, body, false);
    }

    if (to_lower_ascii(transfer_encoding).find("chunked") != std::string::npos) {
        std::string out;
        decode_chunked_body(payload, out);
        return out;
    }
    if (!content_length.empty() &&
        content_length.find_first_not_of("0123456789") == std::string::npos) {
        size_t len = (size_t)std::strtoull(content_length.c_str(), nullptr, 10);
        if (len < payload.size()) payload.resize(len);
    }
    return payload;
}
#endif  // _WIN32

}  // namespace vortex
#endif  // VORTEX_NET_CORE_H