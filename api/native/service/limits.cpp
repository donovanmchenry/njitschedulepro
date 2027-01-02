#include "limits.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <curl/curl.h>
#include <hiredis.h>
#include <hiredis_ssl.h>
#include <mutex>
#include <openssl/ssl.h>
#include <unordered_map>

namespace njit {
namespace {
using Clock = std::chrono::steady_clock;

struct Rule {
    std::string key;
    int limit;
    int ttl;
    const char* message;
};

constexpr auto acquire_script = R"(
for index,key in ipairs(KEYS) do
  local count=tonumber(redis.call('GET',key) or '0')
  if count>=tonumber(ARGV[(index-1)*2+1]) then
    return {index,redis.call('TTL',key)}
  end
end
for index,key in ipairs(KEYS) do
  local ttl=tonumber(ARGV[(index-1)*2+2])
  if redis.call('INCR',key)==1 and ttl>0 then redis.call('EXPIRE',key,ttl) end
end
return {0,0}
)";

std::string url_part(CURLU* url, CURLUPart part, unsigned flags = CURLU_URLDECODE) {
    char* output = nullptr;
    if (curl_url_get(url, part, &output, flags) != CURLUE_OK) return {};
    auto value = std::unique_ptr<char, decltype(&curl_free)>(output, curl_free);
    return value.get();
}

[[noreturn]] void denied(const Rule& rule, int retry) {
    std::string message(rule.message);
    if (retry > 0) {
        const auto mins = (retry + 59) / 60;
        message += " Try again in about " + std::to_string(mins) + (mins == 1 ? " minute." : " minutes.");
    }
    throw ApiError(429, message, retry);
}
}  // namespace

struct Limits::Store {
    using Connection = std::unique_ptr<redisContext, decltype(&redisFree)>;
    using Tls = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Reply = std::unique_ptr<redisReply, decltype(&freeReplyObject)>;

    std::mutex mutex;
    Tls ssl{nullptr, SSL_CTX_free};
    Connection connection{nullptr, redisFree};
    std::string host, user, password, database;
    int port = 6379;
    bool tls = false;
    const std::string endpoint = env("REDIS_URL");
    const std::string prefix = env("RATE_LIMIT_KEY_PREFIX", "schedule-pro") + ":rate-limit:";
    const int global_limit = env_int("AI_GLOBAL_TOTAL_LIMIT", 7000);
    const int total_limit = env_int("AI_TOTAL_LIMIT_PER_USER", 15);
    const int daily_limit = env_int("AI_DAILY_LIMIT_PER_USER", 5);
    const int hourly_limit = env_int("AI_HOURLY_LIMIT_PER_USER", 3);
    const int solve_limit = env_int("SOLVE_RATE_LIMIT_PER_MINUTE", 30);
    const std::string start = utc_now();
    std::unordered_map<std::string, std::pair<long long, Clock::time_point>> counters;
    Clock::time_point cleanup_at{};

    Store() {
        if (endpoint.empty()) return;
        auto url = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>(curl_url(), curl_url_cleanup);
        if (!url || curl_url_set(url.get(), CURLUPART_URL, endpoint.c_str(), CURLU_NON_SUPPORT_SCHEME) != CURLUE_OK) {
            throw std::runtime_error("Invalid Redis URL");
        }
        const auto scheme = url_part(url.get(), CURLUPART_SCHEME, 0);
        if (scheme != "redis" && scheme != "rediss") throw std::runtime_error("Invalid Redis scheme");
        tls = scheme == "rediss";
        host = url_part(url.get(), CURLUPART_HOST);
        if (host.starts_with('[') && host.ends_with(']')) host = host.substr(1, host.size() - 2);
        if (host.empty()) throw std::runtime_error("Redis host is required");
        auto raw_port = url_part(url.get(), CURLUPART_PORT);
        if (!raw_port.empty()) port = std::stoi(raw_port);
        user = url_part(url.get(), CURLUPART_USER);
        password = url_part(url.get(), CURLUPART_PASSWORD);
        auto path = url_part(url.get(), CURLUPART_PATH);
        if (path.size() > 1) database = path.substr(1);
    }

    std::string backend() const { return endpoint.empty() ? "memory" : "redis"; }

    [[noreturn]] void unavailable() {
        connection.reset();
        throw ApiError(503, "Shared rate limiting is temporarily unavailable");
    }

    Reply raw(const std::vector<std::string>& args) {
        std::vector<const char*> values;
        std::vector<std::size_t> lengths;
        for (const auto& arg : args) {
            values.push_back(arg.data());
            lengths.push_back(arg.size());
        }
        Reply reply(static_cast<redisReply*>(redisCommandArgv(connection.get(), args.size(), values.data(), lengths.data())),
                    freeReplyObject);
        if (!reply || reply->type == REDIS_REPLY_ERROR) unavailable();
        return reply;
    }

    Reply command(const std::vector<std::string>& args) {
        if (!connection) {
            const timeval timeout{1, 500000};
            connection.reset(redisConnectWithTimeout(host.c_str(), port, timeout));
            if (!connection || connection->err || redisSetTimeout(connection.get(), timeout) != REDIS_OK) unavailable();
            if (tls) {
                if (!ssl) {
                    const auto ca = env("SSL_CERT_FILE");
                    Tls context(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
                    if (!context || SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1) unavailable();
                    SSL_CTX_set_verify(context.get(), SSL_VERIFY_PEER, nullptr);
                    const int trusted = ca.empty() ? SSL_CTX_set_default_verify_paths(context.get()) :
                        SSL_CTX_load_verify_locations(context.get(), ca.c_str(), nullptr);
                    if (trusted != 1) unavailable();
                    ssl = std::move(context);
                }
                auto session = std::unique_ptr<SSL, decltype(&SSL_free)>(SSL_new(ssl.get()), SSL_free);
                if (!session) unavailable();
                auto* verification = SSL_get0_param(session.get());
                if (X509_VERIFY_PARAM_set1_ip_asc(verification, host.c_str()) != 1 &&
                    (SSL_set1_host(session.get(), host.c_str()) != 1 ||
                     SSL_set_tlsext_host_name(session.get(), host.c_str()) != 1)) unavailable();
                if (redisInitiateSSL(connection.get(), session.get()) != REDIS_OK) unavailable();
                session.release();
            }
            if (!password.empty()) {
                if (user.empty()) raw({"AUTH", password});
                else raw({"AUTH", user, password});
            }
            if (!database.empty()) raw({"SELECT", database});
        }
        return raw(args);
    }

    std::vector<Rule> ai_rules(const std::string& address) const {
        const auto device = prefix + "ai:user:" + sha256(address).substr(0, 32) + ':';
        return {
            {prefix + "ai:global", global_limit, 0, "The shared AI quota is currently exhausted."},
            {device + "total", total_limit, 2592000, "This device has reached its AI request allowance."},
            {device + "daily", daily_limit, 86400, "This device has reached its daily AI request allowance."},
            {device + "hourly", hourly_limit, 3600, "Too many AI requests from this device."},
        };
    }

    void reserve(const std::vector<Rule>& rules) {
        if (!endpoint.empty()) {
            std::vector<std::string> arguments{"EVAL", acquire_script, std::to_string(rules.size())};
            for (const auto& rule : rules) arguments.push_back(rule.key);
            for (const auto& rule : rules) {
                arguments.push_back(std::to_string(rule.limit));
                arguments.push_back(std::to_string(rule.ttl));
            }
            const auto reply = command(arguments);
            if (reply->type != REDIS_REPLY_ARRAY || reply->elements != 2) unavailable();
            const auto index = reply->element[0]->integer;
            if (index > 0 && static_cast<std::size_t>(index) <= rules.size()) {
                denied(rules[index - 1], static_cast<int>(reply->element[1]->integer));
            }
            return;
        }

        const auto now = Clock::now();
        if (now >= cleanup_at) {
            std::erase_if(counters, [&](const auto& item) { return item.second.second <= now; });
            cleanup_at = now + std::chrono::seconds(30);
        }
        for (const auto& rule : rules) {
            const auto it = counters.find(rule.key);
            if (it != counters.end() && it->second.second > now && it->second.first >= rule.limit) {
                denied(rule, rule.ttl ? std::chrono::ceil<std::chrono::seconds>(it->second.second - now).count() : 0);
            }
        }
        for (const auto& rule : rules) {
            auto& [count, expires] = counters[rule.key];
            if (expires <= now) {
                count = 0;
                expires = rule.ttl ? now + std::chrono::seconds(rule.ttl) : Clock::time_point::max();
            }
            ++count;
        }
    }

    std::vector<long long> get(const std::vector<std::string>& keys) {
        std::vector<long long> result;
        if (!endpoint.empty()) {
            std::vector<std::string> args{"MGET"};
            args.insert(args.end(), keys.begin(), keys.end());
            const auto reply = command(args);
            if (reply->type != REDIS_REPLY_ARRAY || reply->elements != keys.size()) unavailable();
            for (std::size_t i = 0; i < keys.size(); ++i) {
                const auto* element = reply->element[i];
                result.push_back(element->type == REDIS_REPLY_STRING ? std::stoll(element->str) : 0);
            }
        } else {
            const auto now = Clock::now();
            for (const auto& key : keys) {
                const auto it = counters.find(key);
                result.push_back(it != counters.end() && it->second.second > now ? it->second.first : 0);
            }
        }
        return result;
    }

    json usage(const std::vector<Rule>& rules) {
        std::vector<std::string> keys;
        for (const auto& rule : rules) keys.push_back(rule.key);
        const auto count = get(keys);
        const auto remaining = [&](std::size_t i) { return std::max(0LL, rules[i].limit - count[i]); };
        return {{"daily_count", count[2]}, {"hourly_count", count[3]}, {"total_count", count[1]},
                {"daily_remaining", remaining(2)}, {"hourly_remaining", remaining(3)},
                {"total_remaining", remaining(1)}, {"global_remaining", remaining(0)},
                {"storage_backend", backend()}};
    }
};

Limits::Limits() : store(std::make_unique<Store>()) {}
Limits::~Limits() = default;

void Limits::solve(const std::string& address) {
    std::lock_guard guard(store->mutex);
    store->reserve({{store->prefix + "solve:user:" + sha256(address).substr(0, 32) + ":minute",
                     store->solve_limit, 60, "Too many schedule requests."}});
}

json Limits::ai(const std::string& address) {
    std::lock_guard guard(store->mutex);
    auto rules = store->ai_rules(address);
    store->reserve(rules);
    return store->usage(rules);
}

json Limits::usage(const std::string& address) {
    std::lock_guard guard(store->mutex);
    return store->usage(store->ai_rules(address));
}

json Limits::stats() {
    std::lock_guard guard(store->mutex);
    const auto& key = store->prefix;
    const auto values = store->get({key + "ai:global", key + "ai:successful", key + "ai:input_tokens", key + "ai:output_tokens"});
    std::string started = store->start;
    if (!store->endpoint.empty()) {
        store->command({"SET", key + "started_at", started, "NX"});
        const auto reply = store->command({"GET", key + "started_at"});
        if (reply->type == REDIS_REPLY_STRING) started.assign(reply->str, reply->len);
    }
    return {{"total_requests", values[0]}, {"successful_requests", values[1]}, {"input_tokens", values[2]},
            {"output_tokens", values[3]}, {"total_limit", store->global_limit},
            {"remaining", std::max(0LL, store->global_limit - values[0])},
            {"percentage_used", std::round(10000.0 * values[0] / store->global_limit) / 100},
            {"started_at", started}, {"storage_backend", store->backend()}};
}

json Limits::health() {
    std::lock_guard guard(store->mutex);
    bool healthy = true;
    try {
        if (!store->endpoint.empty()) store->command({"PING"});
    } catch (const ApiError&) {
        healthy = false;
    }
    return {{"backend", store->backend()}, {"healthy", healthy}};
}

void Limits::tokens(int input, int output) {
    std::lock_guard guard(store->mutex);
    const std::array values{
        std::pair{store->prefix + "ai:successful", 1},
        std::pair{store->prefix + "ai:input_tokens", input},
        std::pair{store->prefix + "ai:output_tokens", output},
    };
    if (store->endpoint.empty()) {
        for (const auto& [key, count] : values) {
            auto& counter = store->counters[key];
            counter.first += count;
            counter.second = Clock::time_point::max();
        }
        return;
    }
    store->command({"EVAL", "for i,key in ipairs(KEYS) do redis.call('INCRBY',key,ARGV[i]) end return 1",
                    "3", values[0].first, values[1].first, values[2].first,
                    "1", std::to_string(input), std::to_string(output)});
}

}  // namespace njit
