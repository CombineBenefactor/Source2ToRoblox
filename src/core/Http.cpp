#include "core/Http.h"

#include "core/Util.h"

#include <Windows.h>
#include <winhttp.h>

#include <format>
#include <mutex>
#include <random>

namespace s2r {

namespace {

HINTERNET session() {
    static HINTERNET s = [] {
        HINTERNET h = WinHttpOpen(L"Source2ToRoblox/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
        if (!h)
            h = WinHttpOpen(L"Source2ToRoblox/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (h) {
            DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
            protocols |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
            if (!WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
                protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
                WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
            }
        }
        return h;
    }();
    return s;
}

std::string lastErrorText(const char* what) { return std::format("{} failed (WinHTTP error {})", what, GetLastError()); }

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() {
        if (h) WinHttpCloseHandle(h);
    }
};

} // namespace

HttpResponse httpSend(const HttpRequest& req) {
    HttpResponse resp;
    HINTERNET s = session();
    if (!s) {
        resp.error = lastErrorText("WinHttpOpen");
        return resp;
    }
    std::wstring url = widen(req.url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 4096;
    wchar_t extra[4096] = {};
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 4096;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
        resp.error = lastErrorText("WinHttpCrackUrl");
        return resp;
    }
    std::wstring fullPath = std::wstring(path) + extra;

    Handle conn{WinHttpConnect(s, host, uc.nPort, 0)};
    if (!conn.h) {
        resp.error = lastErrorText("WinHttpConnect");
        return resp;
    }
    DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    Handle request{WinHttpOpenRequest(conn.h, widen(req.method).c_str(), fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, flags)};
    if (!request.h) {
        resp.error = lastErrorText("WinHttpOpenRequest");
        return resp;
    }
    WinHttpSetTimeouts(request.h, req.timeoutMs, req.timeoutMs, req.timeoutMs, req.timeoutMs);
    if (req.decompress) {
        DWORD d = WINHTTP_DECOMPRESSION_FLAG_ALL;
        WinHttpSetOption(request.h, WINHTTP_OPTION_DECOMPRESSION, &d, sizeof(d));
    }
    std::wstring headers;
    for (auto& [k, v] : req.headers) headers += widen(k) + L": " + widen(v) + L"\r\n";
    BOOL ok = WinHttpSendRequest(request.h, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
                                 headers.empty() ? 0 : static_cast<DWORD>(-1L),
                                 req.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<uint8_t*>(req.body.data()),
                                 static_cast<DWORD>(req.body.size()), static_cast<DWORD>(req.body.size()), 0);
    if (!ok) {
        resp.error = lastErrorText("WinHttpSendRequest");
        return resp;
    }
    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        resp.error = lastErrorText("WinHttpReceiveResponse");
        return resp;
    }
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status,
                        &size, WINHTTP_NO_HEADER_INDEX);
    resp.status = static_cast<int>(status);

    DWORD hdrSize = 0;
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &hdrSize,
                        WINHTTP_NO_HEADER_INDEX);
    if (hdrSize > 0) {
        std::wstring raw(hdrSize / sizeof(wchar_t), L'\0');
        if (WinHttpQueryHeaders(request.h, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &hdrSize,
                                WINHTTP_NO_HEADER_INDEX)) {
            for (auto& line : split(narrow(raw), '\n')) {
                auto colon = line.find(':');
                if (colon == std::string::npos) continue;
                resp.headers[toLower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
            }
        }
    }

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail)) {
            resp.error = lastErrorText("WinHttpQueryDataAvailable");
            break;
        }
        if (avail == 0) break;
        size_t pos = resp.body.size();
        resp.body.resize(pos + avail);
        DWORD read = 0;
        if (!WinHttpReadData(request.h, resp.body.data() + pos, avail, &read)) {
            resp.error = lastErrorText("WinHttpReadData");
            break;
        }
        resp.body.resize(pos + read);
    }
    return resp;
}

MultipartBuilder::MultipartBuilder() {
    std::random_device rd;
    boundary_ = std::format("----S2RBoundary{:08x}{:08x}", rd(), rd());
}

void MultipartBuilder::addField(const std::string& name, const std::string& value, const std::string& contentType) {
    std::string head = std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"\r\nContent-Type: {}\r\n\r\n", boundary_, name,
                                   contentType);
    body_.insert(body_.end(), head.begin(), head.end());
    body_.insert(body_.end(), value.begin(), value.end());
    body_.push_back('\r');
    body_.push_back('\n');
}

void MultipartBuilder::addFile(const std::string& name, const std::string& fileName, const std::string& contentType,
                               const std::vector<uint8_t>& data) {
    std::string head = std::format("--{}\r\nContent-Disposition: form-data; name=\"{}\"; filename=\"{}\"\r\nContent-Type: {}\r\n\r\n",
                                   boundary_, name, fileName, contentType);
    body_.insert(body_.end(), head.begin(), head.end());
    body_.insert(body_.end(), data.begin(), data.end());
    body_.push_back('\r');
    body_.push_back('\n');
}

std::vector<uint8_t> MultipartBuilder::finish() {
    std::string tail = std::format("--{}--\r\n", boundary_);
    body_.insert(body_.end(), tail.begin(), tail.end());
    return std::move(body_);
}

} // namespace s2r
