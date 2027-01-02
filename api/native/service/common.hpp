#pragma once

#include "catalog.hpp"
#include "ingest.hpp"

#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>

namespace njit {

using nlohmann::json;

struct ApiError : std::runtime_error {
    int status;
    int retry_after;
    ApiError(int status, const std::string& message, int retry_after = 0)
        : std::runtime_error(message), status(status), retry_after(retry_after) {}
};

std::string env(const char* name, std::string fallback = {});
int env_int(const char* name, int fallback);
std::string read_file(const std::filesystem::path& path);
std::string sha256(std::string_view value);
std::string url_encode(std::string_view value);
std::string gunzip(std::string_view value);
std::string utc_now();
std::string base64url(std::string_view value);
std::string unbase64url(std::string value);
std::string text(const json& value);
json parse_body(std::string_view value);
std::string ampm(int minutes);

struct HttpResult {
    long status;
    std::string body;
};

class HttpSession {
public:
    HttpSession();
    ~HttpSession();
    HttpSession(const HttpSession&) = delete;
    HttpSession& operator=(const HttpSession&) = delete;
    HttpResult request(const std::string& url, const std::vector<std::string>& headers = {},
                       std::optional<std::string> body = std::nullopt, long timeout = 10,
                       bool redirects = true);

private:
    void* handle;
};

}  // namespace njit
