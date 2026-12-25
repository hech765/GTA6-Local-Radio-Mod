#pragma once

#include "common.hpp"
#include <atomic>
#include <filesystem>
#include <string>

namespace lr::http {

struct Response {
    int status_code = 0;
    std::string body;
    std::string content_type;
    std::string error;
    std::string final_url;
    bool ok() const { return status_code >= 200 && status_code < 300 && error.empty(); }
};

// Perform a GET or POST request via dynamically loaded winhttp.dll (supports HTTP & HTTPS).
Response request(const std::string& method,
                 const std::string& url,
                 const std::string& body = {},
                 const std::string& extra_headers = {},
                 int timeout_ms = 15000);

// Stream a GET URL directly to a local file (writes to .part and atomically renames on success).
bool download_to_file(const std::string& url,
                      const std::filesystem::path& dest_path,
                      const std::string& extra_headers,
                      const std::atomic<bool>& running,
                      int timeout_ms = 60000,
                      std::string* out_error = nullptr,
                      std::string* out_content_type = nullptr);

} // namespace lr::http
