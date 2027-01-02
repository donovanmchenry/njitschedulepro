#include "catalog_data.hpp"
#include "exports.hpp"
#include "integrations.hpp"
#include "limits.hpp"

#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <httplib.h>
#include <iostream>
#include <regex>
#include <semaphore>
#include <sstream>

namespace njit {
namespace {
using Clock = std::chrono::steady_clock;
using httplib::Request;
using httplib::Response;

void send(Response& response, const json& value, int status = 200) {
    response.status = status;
    response.set_content(value.dump(), "application/json");
}

int query_integer(const Request& req, const char* key, int fallback) {
    if (!req.has_param(key)) return fallback;
    const auto input = req.get_param_value(key);
    int value;
    const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), value);
    if (error != std::errc{} || end != input.data() + input.size() || value < 0) {
        throw ApiError(422, std::string("Invalid ") + key);
    }
    return value;
}

std::string client(const Request& request) {
    const auto trusted = env("TRUST_PROXY", env("RENDER") == "true" ? "1" : "0");
    const auto headers = request.get_header_value_count("X-Forwarded-For");
    if (trusted == "1" && headers > 0) {
        // Render appends the visitor address. Ignore earlier, caller-supplied hops.
        const auto forwarded = request.get_header_value("X-Forwarded-For", "", headers - 1);
        const auto comma = forwarded.rfind(',');
        const std::string address(scheduler::trim(std::string_view(forwarded).substr(
            comma == std::string::npos ? 0 : comma + 1)));
        in_addr ipv4{};
        in6_addr ipv6{};
        if (inet_pton(AF_INET, address.c_str(), &ipv4) == 1 ||
            inet_pton(AF_INET6, address.c_str(), &ipv6) == 1) return address;
    }
    return request.remote_addr;
}

void cache_headers(const Request& request, Response& response, const std::string& etag,
                   const std::string& raw) {
    const auto header = '"' + etag + '"';
    response.set_header("ETag", header);
    response.set_header("Cache-Control", "public, max-age=300, s-maxage=300, stale-while-revalidate=86400");
    if (request.get_header_value("If-None-Match") == header) response.status = 304;
    else response.set_content(raw, "application/json");
}

template<class T>
class TimedCache {
public:
    std::optional<T> get(const std::string& key) {
        std::lock_guard guard(mutex);
        const auto it = entries.find(key);
        if (it == entries.end()) return std::nullopt;
        if (it->second.first <= Clock::now()) {
            entries.erase(it);
            return std::nullopt;
        }
        return it->second.second;
    }

    void put(std::string key, T value, std::chrono::seconds ttl, std::size_t limit) {
        std::lock_guard guard(mutex);
        if (entries.size() >= limit) {
            const auto oldest = std::min_element(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
                return a.second.first < b.second.first;
            });
            entries.erase(oldest);
        }
        entries.insert_or_assign(std::move(key), std::pair{Clock::now() + ttl, std::move(value)});
    }

private:
    std::mutex mutex;
    std::unordered_map<std::string, std::pair<Clock::time_point, T>> entries;
};

struct Published {
    std::shared_ptr<const CatalogData> catalog;
    std::uint64_t generation;
};

class Application {
public:
    Application()
        : data_dir(env("NJIT_DATA_DIR", std::filesystem::exists("api/data") ? "api/data" : "data")),
          integrations(data_dir),
          solve_slots(env_int("SOLVE_CONCURRENCY", 1)),
          catalog_dir(env("NJIT_CATALOG_DIR", std::filesystem::exists("/app/courseschedules")
              ? "/app/courseschedules" : std::filesystem::exists("courseschedules") ? "courseschedules" : "../courseschedules")) {
        try {
            if (env("NJIT_REMOTE_CATALOG", "1") == "1") publish(remote_catalog("main"));
            else publish(local_catalog(catalog_dir));
        } catch (const std::exception& error) {
            std::cerr << "Catalog startup: " << error.what() << '\n';
            publish(local_catalog(catalog_dir));
        }
    }

    void routes(httplib::Server& server) {
        server.set_read_timeout(10, 0).set_write_timeout(20, 0).set_payload_max_length(16 * 1024 * 1024);
        server.new_task_queue = [] { return new httplib::ThreadPool(env_int("HTTP_WORKERS", 8), 128); };
        server.set_pre_routing_handler([](const Request& req, Response& res) {
            res.set_header("Timing-Allow-Origin", "*");
            res.set_header("Access-Control-Expose-Headers", "ETag, Server-Timing, X-Response-Time, X-Schedule-Cache");
            const auto origin = req.get_header_value("Origin");
            std::istringstream allowed(env("ALLOWED_ORIGINS", "https://www.njitschedulepro.com,https://njitschedulepro.com"));
            std::string item;
            bool match = origin == "http://localhost:3000" || origin == "http://localhost:3001";
            while (std::getline(allowed, item, ',')) if (scheduler::trim(item) == origin) match = true;
            if (!origin.empty() && match) {
                res.set_header("Access-Control-Allow-Origin", origin);
                res.set_header("Access-Control-Allow-Credentials", "true");
                res.set_header("Vary", "Origin");
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });
        server.Options(R"(/.*)", [](const Request& req, Response& res) {
            res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            res.set_header("Access-Control-Allow-Headers", req.get_header_value("Access-Control-Request-Headers"));
            res.status = 204;
        });
        server.set_error_handler([](const Request&, Response& res) {
            if (res.body.empty()) send(res, {{"detail", res.status == 404 ? "Not Found" : "Request failed"}}, res.status);
        });

        get(server, "/", [this](const Request&, Response& res) {
            const auto data = snapshot()->catalog;
            const auto revision = env("RENDER_GIT_COMMIT");
            send(res, {{"status", "healthy"}, {"service", "NJIT Schedule Pro API"}, {"version", "1.0.0"},
                       {"runtime", "cpp"},
                       {"catalog_loaded", !data->rows.empty()}, {"catalog_size", data->rows.size()},
                       {"catalog_terms", data->terms}, {"revision", revision.empty() ? json(nullptr) : json(revision)},
                       {"rate_limiting", limits.health()}});
        });
        get(server, "/ready", [this](const Request&, Response& res) {
            const bool ready = !snapshot()->catalog->rows.empty();
            send(res, {{"ready", ready}}, ready ? 200 : 503);
        });
        get(server, "/openapi.json", [this](const Request&, Response& res) {
            res.set_content(read_file(data_dir / "openapi.json"), "application/json");
        });
        get(server, "/docs", [](const Request&, Response& res) {
            res.set_content(R"(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>NJIT Schedule Pro API</title>
<link rel="stylesheet" href="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui.css">
</head><body><div id="swagger-ui"></div>
<script src="https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui-bundle.js"></script>
<script>SwaggerUIBundle({url: '/openapi.json', dom_id: '#swagger-ui'});</script></body></html>)", "text/html");
        });
        get(server, "/redoc", [](const Request&, Response& res) {
            res.set_content(R"(<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>NJIT Schedule Pro API</title>
</head><body><redoc spec-url="/openapi.json"></redoc>
<script src="https://cdn.jsdelivr.net/npm/redoc@2/bundles/redoc.standalone.js"></script></body></html>)", "text/html");
        });
        post(server, "/reload", [this](const Request& req, Response& res) {
            const auto secret = env("RELOAD_SECRET");
            if (!secret.empty() && sha256(secret) != sha256(req.get_header_value("X-Reload-Secret"))) {
                throw ApiError(401, "Invalid or missing X-Reload-Secret header");
            }
            std::lock_guard guard(mutations);
            try {
                const auto data = req.has_param("revision") ? remote_catalog(req.get_param_value("revision")) : local_catalog(catalog_dir);
                publish(data);
                send(res, {{"status", "reloaded"}, {"offering_count", data->rows.size()},
                           {"loaded_at", data->metadata.value("loaded_at", json(nullptr))}});
            } catch (const ApiError&) {
                throw;
            } catch (const std::exception&) {
                throw ApiError(503, "Catalog reload failed; current catalog was preserved");
            }
        });
        post(server, "/ingest/csv", [this](const Request& req, Response& res) {
            if (!req.form.has_file("file")) throw ApiError(422, "A CSV upload is required");
            const auto file = req.form.get_file("file");
            if (!file.filename.ends_with(".csv")) throw ApiError(400, "File must be a CSV");
            auto parsed = scheduler::import_catalog({file.content}, true);
            if (!parsed) throw ApiError(400, "Invalid CSV catalog");
            std::lock_guard guard(mutations);
            const auto previous = snapshot()->catalog;
            auto rows = previous->rows;
            for (auto& row : parsed->offerings) {
                if (!previous->by_crn.contains(row.crn)) rows.push_back(std::move(row));
            }
            const auto count = rows.size();
            publish(std::make_shared<const CatalogData>(std::move(rows),
                json{{"updated_at", utc_now()}, {"offering_count", count}}));
            send(res, {{"status", "success"}, {"filename", file.filename}, {"new_offerings", parsed->rows},
                       {"added_to_catalog", count - previous->rows.size()}, {"total_catalog_size", count}});
        });
        get(server, "/catalog", [this](const Request& req, Response& res) {
            const auto data = snapshot()->catalog;
            const auto search = lower(req.get_param_value("search")), key = lower(req.get_param_value("course_key"));
            const auto offset = query_integer(req, "offset", 0), limit = query_integer(req, "limit", 100);
            json rows = json::array();
            int total = 0;
            for (std::size_t i = 0; i < data->rows.size(); ++i) {
                const auto& row = data->rows[i];
                const auto course = lower(row.course);
                if ((!key.empty() && course != key) ||
                    (!search.empty() && course.find(search) == course.npos && lower(row.title).find(search) == course.npos)) continue;
                if (total >= offset && rows.size() < static_cast<std::size_t>(limit)) rows.push_back(data->offerings[i]);
                ++total;
            }
            send(res, {{"offerings", std::move(rows)}, {"total", total}, {"limit", limit}, {"offset", offset},
                       {"unique_courses", data->summaries}, {"metadata", data->metadata}});
        });
        get(server, "/catalog/courses", [this](const Request& req, Response& res) {
            const auto data = snapshot()->catalog;
            const auto search = lower(req.get_param_value("search"));
            if (search.empty()) return cache_headers(req, res, data->version, data->index_json);
            json courses = json::array();
            for (const auto& course : data->summaries) {
                if (lower(text(course.at("course_key"))).find(search) != search.npos ||
                    lower(text(course.at("title"))).find(search) != search.npos) courses.push_back(course);
            }
            send(res, {{"version", data->version}, {"courses", courses}, {"total", courses.size()}});
        });
        get(server, R"(/catalog/subjects/([^/]+))", [this](const Request& req, Response& res) {
            const auto data = snapshot()->catalog;
            const auto key = scheduler::ascii_upper(scheduler::trim(req.matches[1].str()));
            const auto found = data->subject_json.find(key);
            if (found == data->subject_json.end()) throw ApiError(404, "Subject not found");
            cache_headers(req, res, sha256(found->second).substr(0, 16), found->second);
        });
        get(server, R"(/catalog/courses/(.+)/sections)", [this](const Request& req, Response& res) {
            const auto data = snapshot()->catalog;
            const auto key = scheduler::ascii_upper(scheduler::trim(req.matches[1].str()));
            const auto it = data->by_course.find(key);
            if (it == data->by_course.end()) throw ApiError(404, "Course not found");
            json sections = json::array();
            for (auto id : it->second) sections.push_back(public_section(data->rows[id]));
            send(res, {{"version", data->version}, {"course_key", key}, {"sections", std::move(sections)}});
        });
        post(server, "/solve", [this](const Request& req, Response& res) { solve(req, res); });
        post(server, "/export/csv", [](const Request& req, Response& res) {
            res.set_header("Content-Disposition", "attachment; filename=njit_schedule.csv");
            res.set_content(export_csv(parse_body(req.body)), "text/csv");
        });
        post(server, "/export/ics", [](const Request& req, Response& res) {
            res.set_header("Content-Disposition", "attachment; filename=njit_schedule.ics");
            res.set_content(export_ics(parse_body(req.body), req.get_param_value("term_start"),
                                       req.get_param_value("term_end")), "text/calendar");
        });
        post(server, "/share", [](const Request& req, Response& res) {
            std::set<std::string> crns;
            const auto schedule = parse_body(req.body);
            for (const auto& offering : schedule_offerings(schedule)) crns.insert(offering.at("crn").get<std::string>());
            if (crns.empty()) throw ApiError(400, "Cannot share an empty schedule");
            std::string joined;
            for (const auto& crn : crns) {
                if (!joined.empty()) joined += ',';
                joined += crn;
            }
            send(res, {{"id", base64url(joined)}});
        });
        get(server, R"(/share/([^/]+))", [this](const Request& req, Response& res) {
            const auto data = snapshot()->catalog;
            std::istringstream decoded(unbase64url(req.matches[1].str()));
            json offerings = json::array();
            std::string crn;
            double credits = 0;
            while (std::getline(decoded, crn, ',')) {
                if (crn.empty()) continue;
                const auto it = data->by_crn.find(crn);
                if (it == data->by_crn.end() || crn.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-") != crn.npos) {
                    throw ApiError(404, "Share link not found or expired");
                }
                offerings.push_back(data->offerings[it->second]);
                credits += data->rows[it->second].credits.value_or(0);
            }
            if (offerings.empty()) throw ApiError(404, "Share link not found or expired");
            send(res, {{"offerings", std::move(offerings)}, {"total_credits", credits}, {"score", 0}});
        });
        post(server, "/professors/ratings", [this](const Request& req, Response& res) {
            send(res, integrations.ratings(parse_body(req.body).at("names").get<std::vector<std::string>>()));
        });
        get(server, R"(/catalog/prerequisites/(.+))", [this](const Request& req, Response& res) {
            send(res, {{"prerequisites", integrations.prerequisite(req.matches[1].str())}});
        });
        post(server, "/catalog/prerequisites", [this](const Request& req, Response& res) {
            const auto keys = parse_body(req.body).at("course_keys").get<std::vector<std::string>>();
            if (keys.size() > 32) throw ApiError(422, "At most 32 courses can be looked up at once");
            json values = json::object();
            for (const auto& key : keys) {
                const auto normalized = scheduler::ascii_upper(scheduler::trim(key));
                if (!normalized.empty() && !values.contains(normalized)) values[normalized] = integrations.prerequisite(normalized);
            }
            send(res, values);
        });
        post(server, "/ai/parse-schedule", [this](const Request& req, Response& res) { interpret(req, res); });
        get(server, "/ai/usage", [this](const Request& req, Response& res) { send(res, limits.usage(client(req))); });
        get(server, "/ai/global-stats", [this](const Request&, Response& res) { send(res, limits.stats()); });
    }

private:
    mutable std::mutex snapshot_mutex;
    std::shared_ptr<const Published> current;
    std::mutex mutations;
    std::uint64_t generation = 0;
    Limits limits;
    const std::filesystem::path data_dir;
    Integrations integrations;
    TimedCache<std::string> solve_cache;
    TimedCache<AiResult> ai_cache;
    std::counting_semaphore<> solve_slots;
    std::filesystem::path catalog_dir;

    std::shared_ptr<const Published> snapshot() const {
        std::lock_guard lock(snapshot_mutex);
        return current;
    }

    void publish(std::shared_ptr<const CatalogData> data) {
        auto replacement = std::make_shared<const Published>(Published{std::move(data), ++generation});
        std::lock_guard lock(snapshot_mutex);
        current = std::move(replacement);
    }

    static auto guarded(httplib::Server::Handler handler) {
        return [handler = std::move(handler)](const Request& req, Response& res) {
            const auto start = Clock::now();
            try {
                handler(req, res);
            } catch (const ApiError& error) {
                if (error.retry_after > 0) res.set_header("Retry-After", std::to_string(error.retry_after));
                send(res, {{"detail", error.what()}}, error.status);
            } catch (const json::exception&) {
                send(res, {{"detail", "Invalid request data"}}, 422);
            } catch (const std::exception& error) {
                std::cerr << "Request failed: " << error.what() << '\n';
                send(res, {{"detail", "Internal server error"}}, 500);
            }
            const auto time = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
            const auto solve = res.get_header_value("Server-Timing");
            if (!solve.empty()) {
                auto it = res.headers.find("Server-Timing");
                if (it != res.headers.end()) res.headers.erase(it);
            }
            res.set_header("Server-Timing", (solve.empty() ? "" : solve + ", ") + "app;dur=" + std::to_string(time));
            res.set_header("X-Response-Time", std::to_string(time) + "ms");
        };
    }

    static void get(httplib::Server& server, const std::string& path, httplib::Server::Handler handler) {
        server.Get(path, guarded(std::move(handler)));
    }
    static void post(httplib::Server& server, const std::string& path, httplib::Server::Handler handler) {
        server.Post(path, guarded(std::move(handler)));
    }

    void solve(const Request& req, Response& res) {
        const auto payload = parse_body(req.body);
        limits.solve(client(req));
        const auto current_snapshot = snapshot();
        const auto& data = *current_snapshot->catalog;
        const auto query = solve_request(payload, data);
        const auto key = std::to_string(current_snapshot->generation) + ':' + sha256(payload.dump());
        const bool cacheable = query.max_results <= 100;
        const auto reply_cached = [&](const char* label) {
            if (cacheable) {
                if (auto cached = solve_cache.get(key)) {
                    res.set_header("X-Schedule-Cache", "HIT");
                    res.set_header("Server-Timing", label);
                    res.set_content(std::move(*cached), "application/json");
                    return true;
                }
            }
            return false;
        };
        if (reply_cached("solve;dur=0;desc=cache-hit")) return;
        const auto start = Clock::now();
        std::string body;
        {
            solve_slots.acquire();
            struct Release {
                std::counting_semaphore<>& slot;
                ~Release() { slot.release(); }
            } release{solve_slots};
            if (reply_cached("solve;dur=0;desc=cache-hit-after-wait")) return;
            auto depth = query.required.size() + query.pinned.size();
            for (const auto& group : query.groups) depth += group.first + 1;
            const auto result = depth > 512 ? std::optional(scheduler::Result{{}, 0, false}) : data.index->solve(query);
            if (!result) throw ApiError(422, "The requested sections could not be evaluated by the native scheduler");
            body = data.schedule_response(*result);
            if (cacheable) solve_cache.put(key, body, std::chrono::seconds(300), 64);
        }
        res.set_header("X-Schedule-Cache", "MISS");
        res.set_header("Server-Timing", "solve;dur=" + std::to_string(std::chrono::duration<double, std::milli>(Clock::now() - start).count()));
        res.set_content(std::move(body), "application/json");
    }

    void interpret(const Request& req, Response& res) {
        const auto prompt = parse_body(req.body).at("prompt").get<std::string>();
        const auto length = std::count_if(prompt.begin(), prompt.end(), [](unsigned char c) { return (c & 0xc0) != 0x80; });
        if (length < 3 || length > 1000) throw ApiError(422, "Prompt must contain 3 to 1000 characters");
        const auto usage = limits.ai(client(req));
        const auto current_snapshot = snapshot();
        std::istringstream parts(lower(prompt));
        std::string normalized, part;
        while (parts >> part) {
            if (!normalized.empty()) normalized += ' ';
            normalized += part;
        }
        const auto key = std::to_string(current_snapshot->generation) + ':' + sha256(normalized);
        auto result = ai_cache.get(key);
        const auto hit = result.has_value();
        const auto start = Clock::now();
        if (!result) {
            result = integrations.interpret(prompt, *current_snapshot->catalog);
            ai_cache.put(key, *result, std::chrono::hours(1), 256);
            try {
                limits.tokens(result->input_tokens, result->output_tokens);
            } catch (const ApiError&) {
                std::cerr << "AI token telemetry unavailable\n";
            }
        }
        const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        send(res, {{"success", true}, {"constraints", result->constraints}, {"confidence", result->confidence},
            {"usage", usage}, {"meta", {{"model", result->model}, {"duration_ms", hit ? 0 : duration},
             {"input_tokens", hit ? 0 : result->input_tokens}, {"output_tokens", hit ? 0 : result->output_tokens},
             {"cache_hit", hit}}}});
    }
};
}  // namespace
}  // namespace njit

int main() {
    try {
        njit::Application app;
        httplib::Server server;
        app.routes(server);
        const auto port = njit::env_int("PORT", 8000);
        const auto host = njit::env("BIND_ADDRESS", "0.0.0.0");
        if (port > 65535 || !server.bind_to_port(host, port)) {
            std::cerr << "Could not bind the scheduler API\n";
            return 1;
        }
        std::cout << "NJIT Schedule Pro API listening on " << host << ':' << port << std::endl;
        return server.listen_after_bind() ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "Could not start the scheduler API: " << error.what() << '\n';
        return 1;
    }
}
