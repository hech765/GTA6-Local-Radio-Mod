#include "http_client.hpp"
#include <winhttp.h>
#include <fstream>
#include <vector>

namespace lr::http {
namespace {

// Dynamically load winhttp.dll so local_radio.asi never adds a hard static DLL import
// and loads zero networking code when no links.txt files exist.
struct WinHttpApi {
    HMODULE mod = nullptr;
    decltype(&WinHttpOpen) open = nullptr;
    decltype(&WinHttpConnect) connect = nullptr;
    decltype(&WinHttpOpenRequest) open_req = nullptr;
    decltype(&WinHttpSendRequest) send_req = nullptr;
    decltype(&WinHttpReceiveResponse) recv_resp = nullptr;
    decltype(&WinHttpQueryHeaders) query_headers = nullptr;
    decltype(&WinHttpQueryDataAvailable) query_avail = nullptr;
    decltype(&WinHttpReadData) read_data = nullptr;
    decltype(&WinHttpCloseHandle) close_handle = nullptr;
    decltype(&WinHttpSetTimeouts) set_timeouts = nullptr;
    decltype(&WinHttpCrackUrl) crack_url = nullptr;
    bool ready = false;

    static WinHttpApi& get() {
        static WinHttpApi api;
        return api;
    }

    template <typename Fn>
    static Fn load_proc(HMODULE m, const char* name) {
        return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, name)));
    }

    WinHttpApi() {
        mod = LoadLibraryW(L"winhttp.dll");
        if (!mod) return;
        open          = load_proc<decltype(open)>(mod, "WinHttpOpen");
        connect       = load_proc<decltype(connect)>(mod, "WinHttpConnect");
        open_req      = load_proc<decltype(open_req)>(mod, "WinHttpOpenRequest");
        send_req      = load_proc<decltype(send_req)>(mod, "WinHttpSendRequest");
        recv_resp     = load_proc<decltype(recv_resp)>(mod, "WinHttpReceiveResponse");
        query_headers = load_proc<decltype(query_headers)>(mod, "WinHttpQueryHeaders");
        query_avail   = load_proc<decltype(query_avail)>(mod, "WinHttpQueryDataAvailable");
        read_data     = load_proc<decltype(read_data)>(mod, "WinHttpReadData");
        close_handle  = load_proc<decltype(close_handle)>(mod, "WinHttpCloseHandle");
        set_timeouts  = load_proc<decltype(set_timeouts)>(mod, "WinHttpSetTimeouts");
        crack_url     = load_proc<decltype(crack_url)>(mod, "WinHttpCrackUrl");
        ready = open && connect && open_req && send_req && recv_resp &&
                query_headers && query_avail && read_data && close_handle && set_timeouts && crack_url;
    }
};

struct HandleGuard {
    HINTERNET h = nullptr;
    explicit HandleGuard(HINTERNET handle = nullptr) : h(handle) {}
    ~HandleGuard() {
        if (h) WinHttpApi::get().close_handle(h);
    }
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
};

struct ParsedUrl {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = 80;
    bool is_https = false;
};

bool parse_url(const std::string& url, ParsedUrl& out) {
    auto& api = WinHttpApi::get();
    if (!api.ready) return false;

    std::wstring wurl = utf8_to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host_buf[256]{};
    wchar_t path_buf[4096]{};
    wchar_t extra_buf[4096]{};
    uc.lpszHostName = host_buf;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host_buf));
    uc.lpszUrlPath = path_buf;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path_buf));
    uc.lpszExtraInfo = extra_buf;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extra_buf));

    if (!api.crack_url(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) return false;
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) return false;

    out.host = std::wstring(uc.lpszHostName, uc.dwHostNameLength);
    out.path = std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) +
               std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (out.path.empty()) out.path = L"/";
    out.port = uc.nPort;
    out.is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    return !out.host.empty();
}

bool is_loopback_host(const std::wstring& host) {
    return host == L"127.0.0.1" || host == L"localhost" || host == L"::1" || host == L"[::1]";
}

} // namespace

Response request(const std::string& method,
                 const std::string& url,
                 const std::string& body,
                 const std::string& extra_headers,
                 int timeout_ms) {
    Response resp;
    auto& api = WinHttpApi::get();
    if (!api.ready) { resp.error = "winhttp.dll unavailable"; return resp; }

    ParsedUrl u;
    if (!parse_url(url, u)) { resp.error = "invalid URL"; return resp; }

    DWORD access = is_loopback_host(u.host) ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY;
    HandleGuard session(api.open(L"GTA6-Local-Radio/1.1", access,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) { resp.error = "WinHttpOpen failed"; return resp; }

    api.set_timeouts(session.h, timeout_ms, timeout_ms, timeout_ms, timeout_ms);

    HandleGuard conn(api.connect(session.h, u.host.c_str(), u.port, 0));
    if (!conn.h) { resp.error = "WinHttpConnect failed"; return resp; }

    std::wstring wmethod = utf8_to_wide(method);
    DWORD flags = u.is_https ? WINHTTP_FLAG_SECURE : 0;
    HandleGuard req(api.open_req(conn.h, wmethod.c_str(), u.path.c_str(), nullptr,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!req.h) { resp.error = "WinHttpOpenRequest failed"; return resp; }

    std::wstring wheaders = utf8_to_wide(extra_headers);
    LPCWSTR hdr_ptr = wheaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : wheaders.c_str();
    DWORD hdr_len = wheaders.empty() ? 0 : static_cast<DWORD>(wheaders.size());

    LPVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    DWORD body_len = static_cast<DWORD>(body.size());

    if (!api.send_req(req.h, hdr_ptr, hdr_len, body_ptr, body_len, body_len, 0) ||
        !api.recv_resp(req.h, nullptr)) {
        resp.error = "HTTP request failed (err " + std::to_string(GetLastError()) + ")";
        return resp;
    }

    DWORD status = 0, status_sz = sizeof(status);
    api.query_headers(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
    resp.status_code = static_cast<int>(status);

    wchar_t ct_buf[128]{};
    DWORD ct_sz = sizeof(ct_buf) - sizeof(wchar_t);
    if (api.query_headers(req.h, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
                          ct_buf, &ct_sz, WINHTTP_NO_HEADER_INDEX)) {
        resp.content_type = wide_to_utf8(std::wstring(ct_buf));
    }

    constexpr size_t kMaxMemBody = 8 * 1024 * 1024;
    for (;;) {
        DWORD avail = 0;
        if (!api.query_avail(req.h, &avail)) {
            resp.error = "WinHttpQueryDataAvailable failed (err " + std::to_string(GetLastError()) + ")";
            break;
        }
        if (avail == 0) break;
        if (resp.body.size() + avail > kMaxMemBody) {
            resp.error = "response too large";
            break;
        }
        size_t old_sz = resp.body.size();
        resp.body.resize(old_sz + avail);
        DWORD got = 0;
        if (!api.read_data(req.h, resp.body.data() + old_sz, avail, &got)) {
            resp.body.resize(old_sz);
            resp.error = "WinHttpReadData failed (err " + std::to_string(GetLastError()) + ")";
            break;
        }
        resp.body.resize(old_sz + got);
        if (got == 0) break;
    }
    return resp;
}

bool download_to_file(const std::string& url,
                      const std::filesystem::path& dest_path,
                      const std::string& extra_headers,
                      const std::atomic<bool>& running,
                      int timeout_ms,
                      std::string* out_error,
                      std::string* out_content_type) {
    auto set_err = [&](const std::string& e) { if (out_error) *out_error = e; return false; };
    if (!running.load(std::memory_order_relaxed)) return set_err("aborted");

    auto& api = WinHttpApi::get();
    if (!api.ready) return set_err("winhttp.dll unavailable");

    ParsedUrl u;
    if (!parse_url(url, u)) return set_err("invalid URL");

    DWORD access = is_loopback_host(u.host) ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY;
    HandleGuard session(api.open(L"GTA6-Local-Radio/1.1", access,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.h) return set_err("WinHttpOpen failed");
    int conn_timeout = std::min(timeout_ms, 10000);
    api.set_timeouts(session.h, conn_timeout, conn_timeout, timeout_ms, timeout_ms);

    HandleGuard conn(api.connect(session.h, u.host.c_str(), u.port, 0));
    if (!conn.h) return set_err("WinHttpConnect failed");

    DWORD flags = u.is_https ? WINHTTP_FLAG_SECURE : 0;
    HandleGuard req(api.open_req(conn.h, L"GET", u.path.c_str(), nullptr,
                                 WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!req.h) return set_err("WinHttpOpenRequest failed");

    std::wstring wheaders = utf8_to_wide(extra_headers);
    LPCWSTR hdr_ptr = wheaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : wheaders.c_str();
    DWORD hdr_len = wheaders.empty() ? 0 : static_cast<DWORD>(wheaders.size());

    if (!api.send_req(req.h, hdr_ptr, hdr_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !api.recv_resp(req.h, nullptr)) {
        return set_err("HTTP download request failed (err " + std::to_string(GetLastError()) + ")");
    }

    DWORD status = 0, status_sz = sizeof(status);
    api.query_headers(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
    if (status < 200 || status >= 300) {
        return set_err("HTTP status " + std::to_string(status));
    }

    if (out_content_type) {
        wchar_t ct_buf[128]{};
        DWORD ct_sz = sizeof(ct_buf) - sizeof(wchar_t);
        if (api.query_headers(req.h, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
                              ct_buf, &ct_sz, WINHTTP_NO_HEADER_INDEX)) {
            *out_content_type = wide_to_utf8(std::wstring(ct_buf));
        }
    }

    std::error_code ec;
    if (!dest_path.parent_path().empty()) {
        std::filesystem::create_directories(dest_path.parent_path(), ec);
    }
    std::filesystem::path part_path = dest_path;
    part_path += L".part";

    std::ofstream out(part_path, std::ios::binary | std::ios::trunc);
    if (!out) return set_err("cannot open temp file for writing");

    std::vector<char> buf(32768);
    size_t total_written = 0;
    while (running.load(std::memory_order_relaxed)) {
        DWORD avail = 0;
        if (!api.query_avail(req.h, &avail)) {
            out.close();
            std::filesystem::remove(part_path, ec);
            return set_err("connection error during download (err " + std::to_string(GetLastError()) + ")");
        }
        if (avail == 0) break;
        DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, buf.size()));
        DWORD got = 0;
        if (!api.read_data(req.h, buf.data(), to_read, &got)) {
            out.close();
            std::filesystem::remove(part_path, ec);
            return set_err("read error during download");
        }
        if (got == 0) break;
        out.write(buf.data(), static_cast<std::streamsize>(got));
        if (!out) {
            out.close();
            std::filesystem::remove(part_path, ec);
            return set_err("disk write error");
        }
        total_written += got;
    }
    out.close();

    if (!running.load(std::memory_order_relaxed) || total_written == 0) {
        std::filesystem::remove(part_path, ec);
        return set_err(total_written == 0 ? "empty download" : "aborted");
    }

    std::filesystem::rename(part_path, dest_path, ec);
    if (ec) {
        // Fallback if destination already existed
        std::filesystem::remove(dest_path, ec);
        ec.clear();
        std::filesystem::rename(part_path, dest_path, ec);
        if (ec) {
            std::filesystem::remove(part_path, ec);
            return set_err("failed to finalize downloaded file");
        }
    }
    return true;
}

} // namespace lr::http
