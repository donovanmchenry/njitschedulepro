#include "common.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <ctime>
#include <curl/curl.h>
#include <fstream>
#include <iomanip>
#include <openssl/evp.h>
#include <sstream>
#include <zlib.h>

namespace njit {
namespace {
constexpr std::size_t max_download = 64 * 1024 * 1024;
constexpr std::string_view hex = "0123456789abcdef";

std::size_t receive(char* data, std::size_t size, std::size_t count, void* context) {
    auto& buffer = *static_cast<std::string*>(context);
    const auto length = size * count;
    if (length > max_download - buffer.size()) {
        return 0;
    }
    try {
        buffer.append(data, length);
        return length;
    } catch (...) {
        return 0;
    }
}
}  // namespace

std::string env(const char* name, std::string fallback) {
    if (const auto* value = std::getenv(name); value && *value) {
        return value;
    }
    return fallback;
}

int env_int(const char* name, int fallback) {
    const auto value = env(name);
    if (value.empty()) {
        return fallback;
    }
    int result;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || result < 1) {
        throw std::runtime_error(std::string(name) + " must be a positive integer");
    }
    return result;
}

std::string read_file(const std::filesystem::path& path) {
    if (std::filesystem::file_size(path) > max_download) {
        throw std::runtime_error("Catalog file is too large");
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("Could not read " + path.string());
    }
    return {std::istreambuf_iterator<char>(file), {}};
}

std::string sha256(std::string_view value) {
    std::array<unsigned char, 32> digest{};
    if (EVP_Digest(value.data(), value.size(), digest.data(), nullptr, EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("SHA-256 failed");
    }
    std::string output;
    output.reserve(64);
    for (auto c : digest) {
        output.push_back(hex[c >> 4]);
        output.push_back(hex[c & 15]);
    }
    return output;
}

std::string url_encode(std::string_view value) {
    std::string output;
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            output.push_back(static_cast<char>(c));
        } else {
            output += '%';
            output += hex[c >> 4];
            output += hex[c & 15];
        }
    }
    return output;
}

std::string gunzip(std::string_view value) {
    if (value.size() > max_download) {
        throw std::runtime_error("Catalog download is too large");
    }
    z_stream stream{};
    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK) {
        throw std::runtime_error("Could not initialize catalog decompression");
    }
    auto cleanup = std::unique_ptr<z_stream, decltype(&inflateEnd)>(&stream, inflateEnd);
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(value.data()));
    stream.avail_in = static_cast<uInt>(value.size());
    std::array<unsigned char, 16384> buffer{};
    std::string result;
    int status;
    do {
        stream.next_out = buffer.data();
        stream.avail_out = buffer.size();
        status = inflate(&stream, Z_NO_FLUSH);
        const auto size = buffer.size() - stream.avail_out;
        if (size > max_download - result.size() || (status != Z_OK && status != Z_STREAM_END)) {
            throw std::runtime_error("Invalid or oversized compressed catalog");
        }
        result.append(reinterpret_cast<const char*>(buffer.data()), size);
    } while (status != Z_STREAM_END);
    return result;
}

std::string utc_now() {
    const auto now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    std::ostringstream result;
    result << std::put_time(&tm, "%Y-%m-%dT%H:%M:%S") << 'Z';
    return result.str();
}

std::string base64url(std::string_view value) {
    std::string result(4 * ((value.size() + 2) / 3) + 1, '\0');
    const auto length = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(result.data()),
        reinterpret_cast<const unsigned char*>(value.data()), value.size());
    result.resize(length);
    std::replace(result.begin(), result.end(), '+', '-');
    std::replace(result.begin(), result.end(), '/', '_');
    while (!result.empty() && result.back() == '=') {
        result.pop_back();
    }
    return result;
}

std::string unbase64url(std::string value) {
    if (value.empty() || value.size() > 512 || value.size() % 4 == 1 ||
        value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") != value.npos) {
        return {};
    }
    std::replace(value.begin(), value.end(), '-', '+');
    std::replace(value.begin(), value.end(), '_', '/');
    const auto padding = (4 - value.size() % 4) % 4;
    value.append(padding, '=');
    std::string result(value.size(), '\0');
    const auto length = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(result.data()),
        reinterpret_cast<const unsigned char*>(value.data()), value.size());
    if (length < 0) {
        return {};
    }
    result.resize(static_cast<std::size_t>(length) - padding);
    return result;
}

std::string text(const json& value) {
    if (value.is_null()) {
        return {};
    }
    return value.is_string() ? value.get<std::string>() : value.dump();
}

json parse_body(std::string_view value) {
    auto result = json::parse(value, nullptr, false);
    if (!result.is_object()) {
        throw ApiError(422, "Expected a JSON object");
    }
    return result;
}

std::string ampm(int minutes) {
    const int hour = minutes / 60;
    const int minute = minutes % 60;
    std::ostringstream result;
    result << (hour % 12 ? hour % 12 : 12) << ':' << std::setw(2) << std::setfill('0')
           << minute << (hour >= 12 ? " PM" : " AM");
    return result.str();
}

HttpSession::HttpSession() {
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    handle = initialized == CURLE_OK ? curl_easy_init() : nullptr;
    if (!handle) {
        throw std::runtime_error("Could not initialize the HTTP client");
    }
    curl_easy_setopt(handle, CURLOPT_COOKIEFILE, "");
}

HttpSession::~HttpSession() {
    curl_easy_cleanup(handle);
}

HttpResult HttpSession::request(const std::string& url, const std::vector<std::string>& headers,
                                std::optional<std::string> body, long timeout, bool redirects) {
    HttpResult result{};
    curl_slist* list = nullptr;
    for (const auto& header : headers) {
        auto* next = curl_slist_append(list, header.c_str());
        if (!next) {
            curl_slist_free_all(list);
            throw std::bad_alloc();
        }
        list = next;
    }
    auto cleanup = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>(list, curl_slist_free_all);
    curl_easy_setopt(handle, CURLOPT_URL, url.c_str());
    curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, redirects ? 1L : 0L);
    curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 4L);
    curl_easy_setopt(handle, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(handle, CURLOPT_USERAGENT, "NJITSchedulePro/1.0");
    curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, std::min(timeout, 8L));
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, timeout);
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, &result.body);
    if (body) {
        curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body->size()));
        curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body->data());
    } else {
        curl_easy_setopt(handle, CURLOPT_HTTPGET, 1L);
    }
    const auto status = curl_easy_perform(handle);
    if (status != CURLE_OK) {
        throw std::runtime_error(curl_easy_strerror(status));
    }
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &result.status);
    return result;
}

}  // namespace njit
