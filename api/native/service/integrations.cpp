#include "integrations.hpp"

#include <algorithm>
#include <future>
#include <regex>
#include <set>

namespace njit {
namespace {

bool has(const std::vector<std::string>& values, const std::string& value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

std::vector<std::string> exact_courses(const json& values) {
    static const std::regex format(R"(^\s*([A-Za-z]{2,5})\s*[- ]?\s*(\d{3,4}[A-Za-z]?)\s*$)");
    std::vector<std::string> result;
    for (const auto& item : values) {
        if (!item.is_string()) continue;
        const auto raw = item.get<std::string>();
        std::smatch parts;
        if (std::regex_match(raw, parts, format)) {
            auto key = scheduler::ascii_upper(parts[1].str() + " " + parts[2].str());
            if (!has(result, key)) result.push_back(std::move(key));
        }
    }
    return result;
}

std::string join(const std::vector<std::string>& values, char separator) {
    std::string result;
    for (const auto& value : values) {
        if (!result.empty()) result += separator;
        result += value;
    }
    return result;
}

bool fully_blocked(const json& unavailable, int start, int end) {
    for (const auto* day : {"Mon", "Tue", "Wed", "Thu", "Fri"}) {
        std::vector<std::pair<int, int>> ranges;
        for (const auto& block : unavailable) {
            if (block.at("day") == day && block.at("end_min") > start && block.at("start_min") < end) {
                ranges.emplace_back(std::max(start, block.at("start_min").get<int>()),
                                    std::min(end, block.at("end_min").get<int>()));
            }
        }
        std::sort(ranges.begin(), ranges.end());
        int covered = start;
        for (const auto& [first, last] : ranges) {
            if (first > covered) break;
            covered = std::max(covered, last);
        }
        if (covered < end) return false;
    }
    return true;
}

void validate_intent(const json& extracted) {
    if (!extracted.is_object()) throw ApiError(502, "The AI returned an invalid schedule description");
    for (const auto* name : {"courses", "excluded_courses", "course_groups", "named_requirements",
                             "unavailable_blocks", "unresolved_requests"}) {
        if (extracted.contains(name) && !extracted[name].is_array()) {
            throw ApiError(502, "The AI returned an invalid schedule description");
        }
    }
    constexpr std::array days{"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    for (const auto& block : extracted.value("unavailable_blocks", json::array())) {
        const auto day = block.at("day").get<std::string>();
        const int start = block.at("start_min"), end = block.at("end_min");
        if (std::find(days.begin(), days.end(), day) == days.end() || start < 0 || end > 1440 || start >= end) {
            throw ApiError(502, "The AI returned an invalid schedule description");
        }
    }
    for (const auto* name : {"min_credits", "max_credits"}) {
        if (const auto it = extracted.find(name); it != extracted.end() && !it->is_null()) {
            if (!it->is_number_integer() || *it < 0 || *it > 30) {
                throw ApiError(502, "The AI returned an invalid schedule description");
            }
        }
    }
}

constexpr std::string_view teacher_query = R"(
query TeacherSearch($query: TeacherSearchQuery!) {
  newSearch {
    teachers(query: $query, first: 3) {
      edges { node { legacyId avgRating numRatings wouldTakeAgainPercent } }
    }
  }
}
)";
}  // namespace

AiResult resolve_intent(const json& extracted, const CatalogData& catalog, const json& registry) {
    validate_intent(extracted);
    const auto excluded = exact_courses(extracted.value("excluded_courses", json::array()));
    const auto unavailable = extracted.value("unavailable_blocks", json::array());
    auto confidence = extracted.value("confidence", std::string("medium"));
    json issues = json::array();
    const auto issue = [&](const char* code, bool blocks, std::string message, json source = nullptr) {
        issues.push_back({{"code", code}, {"severity", blocks ? "blocking" : "warning"},
                          {"message", std::move(message)}, {"source_text", std::move(source)}});
        if (blocks) confidence = "low";
    };

    std::vector<std::string> courses;
    for (const auto& course : exact_courses(extracted.value("courses", json::array()))) {
        if (has(excluded, course)) continue;
        if (catalog.by_course.contains(course)) courses.push_back(course);
        else issue("course_not_offered", true, course + " is not offered in the loaded term.", course);
    }
    const auto eligible = [&](const std::string& course) {
        return !has(excluded, course) && !has(courses, course) && catalog.by_course.contains(course);
    };

    json groups = json::array();
    const auto add_group = [&](std::string id, std::string label, const std::vector<std::string>& candidates,
                               int choose, const json& source, json departments, json minimum, json requirement) {
        const auto open = std::count_if(candidates.begin(), candidates.end(), [&](const auto& key) {
            const auto& ids = catalog.by_course.at(key);
            return std::any_of(ids.begin(), ids.end(), [&](auto index) { return catalog.rows[index].status == "Open"; });
        });
        groups.push_back({{"id", std::move(id)}, {"label", label}, {"eligible_course_keys", candidates},
            {"choose", choose}, {"total_course_count", candidates.size()}, {"open_course_count", open},
            {"source_text", source}, {"departments", std::move(departments)}, {"minimum_level", std::move(minimum)},
            {"requirement_id", requirement}});
        if (candidates.size() < static_cast<std::size_t>(choose)) {
            const auto message_label = requirement.is_null() ? label : label.substr(0, label.rfind(" · choose "));
            issue("insufficient_requirement_courses", true,
                  message_label + " has only " + std::to_string(candidates.size()) + " matching courses this term.", source);
        }
    };

    static const std::regex department_format(R"(^[A-Z]{2,5}$)");
    static const std::regex course_format(R"(^([A-Z]{2,5})\s+(\d{3,4})(?:[A-Z])?$)");
    std::size_t index = 0;
    for (const auto& group : extracted.value("course_groups", json::array())) {
        std::vector<std::string> departments;
        for (const auto& raw : group.at("departments")) {
            auto name = scheduler::ascii_upper(scheduler::trim(raw.get<std::string>()));
            if (std::regex_match(name, department_format) && !has(departments, name)) {
                departments.push_back(std::move(name));
            }
        }
        const int minimum = group.at("minimum_level"), choose = group.at("course_count");
        if (departments.empty() || departments.size() > 8 || minimum < 0 || minimum > 9999 || choose < 1 || choose > 8) {
            throw ApiError(502, "The AI returned an invalid course requirement");
        }
        std::vector<std::string> candidates;
        for (const auto& [course, ids] : catalog.by_course) {
            std::smatch match;
            if (eligible(course) && std::regex_match(course, match, course_format) &&
                has(departments, match[1].str()) && std::stoi(match[2].str()) >= minimum) {
                candidates.push_back(course);
            }
        }
        add_group("elective-" + std::to_string(index++) + "-" + lower(join(departments, '-')) + "-" + std::to_string(minimum),
            join(departments, '/') + " elective · " + std::to_string(minimum) + "+ · choose " + std::to_string(choose),
            candidates, choose, group.at("source_text"), departments, minimum, nullptr);
    }

    for (const auto& named : extracted.value("named_requirements", json::array())) {
        const auto& requirements = registry.at("requirements");
        const auto id = named.at("requirement_id");
        const auto definition = std::find_if(requirements.begin(), requirements.end(), [&](const auto& item) {
            return item.at("id") == id;
        });
        if (definition == requirements.end()) throw ApiError(502, "The AI returned an unknown requirement");
        const int choose = named.value("course_count", definition->at("choose").get<int>());
        if (choose < 1 || choose > 8) throw ApiError(502, "The AI returned an invalid course requirement");
        std::vector<std::string> candidates;
        for (const auto& raw : definition->at("course_keys")) {
            const auto key = raw.get<std::string>();
            if (eligible(key)) candidates.push_back(key);
        }
        add_group("requirement-" + text(id), text(definition->at("label")) + " · choose " + std::to_string(choose),
            candidates, choose, named.at("source_text"), json::array(), nullptr, id);
    }

    const auto min_credits = extracted.value("min_credits", json(nullptr));
    const auto max_credits = extracted.value("max_credits", json(nullptr));
    if (!min_credits.is_null() && !max_credits.is_null() && min_credits > max_credits) {
        issue("conflicting_credit_range", true, "The minimum of " + text(min_credits) +
              " credits is greater than the maximum of " + text(max_credits) + ".");
    }
    const auto time = extracted.value("time_preference", json(nullptr));
    const auto strength = extracted.value("time_preference_strength", json(nullptr));
    if (!time.is_null()) {
        const std::map<std::string, std::pair<int, int>> windows{{"morning", {0, 720}},
            {"afternoon", {720, 1020}}, {"evening", {1020, 1440}}};
        const auto it = windows.find(time.get<std::string>());
        if (it == windows.end()) throw ApiError(502, "The AI returned an invalid time preference");
        if (fully_blocked(unavailable, it->second.first, it->second.second)) {
            issue("conflicting_time_constraints", strength == "required",
                  "The unavailable times leave no " + text(time) + " window on weekdays.");
        }
    }

    const auto unresolved = extracted.value("unresolved_requests", json::array());
    for (const auto& value : unresolved) {
        issue("unresolved_request", courses.empty() && groups.empty(),
              "This still needs a course or requirement: " + value.get<std::string>(), value);
    }
    return {{{"schema_version", "1.0"}, {"courses", courses}, {"excluded_courses", excluded},
             {"course_groups", std::move(groups)}, {"unavailable_blocks", unavailable},
             {"min_credits", min_credits}, {"max_credits", max_credits}, {"time_preference", time},
             {"time_preference_strength", strength}, {"delivery_preference", extracted.value("delivery_preference", json(nullptr))},
             {"delivery_preference_strength", extracted.value("delivery_preference_strength", json(nullptr))},
             {"unresolved_requests", unresolved}, {"issues", std::move(issues)}}, std::move(confidence), {}};
}

AiResult Integrations::interpret(const std::string& prompt, const CatalogData& catalog) const {
    const auto key = env("ANTHROPIC_API_KEY");
    if (key.empty()) throw ApiError(503, "AI schedule parsing is not configured");
    const auto model = env("ANTHROPIC_MODEL", "claude-haiku-4-5-20251001");
    const auto schema = json::parse(read_file(data_dir / "ai_schedule_schema.json"));
    const auto registry = json::parse(read_file(data_dir / "requirements/2026-2027.json"));
    const json request{{"model", model}, {"max_tokens", 1536}, {"system", schema.at("system")},
        {"messages", json::array({{{"role", "user"}, {"content", prompt}}})},
        {"output_config", {{"format", {{"type", "json_schema"}, {"schema", schema.at("schema")}}}}}};
    try {
        const auto response = HttpSession().request("https://api.anthropic.com/v1/messages",
            {"Content-Type: application/json", "anthropic-version: 2023-06-01", "x-api-key: " + key},
            request.dump(), 60, false);
        if (response.status != 200) throw ApiError(503, "AI schedule parsing is temporarily unavailable");
        const auto message = json::parse(response.body);
        const auto stop = message.value("stop_reason", std::string{});
        if (stop == "max_tokens" || stop == "refusal") throw ApiError(502, "The AI response stopped with reason: " + stop);
        for (const auto& content : message.at("content")) {
            if (content.at("type") != "text") continue;
            auto result = resolve_intent(json::parse(content.at("text").get<std::string>()), catalog, registry);
            result.model = model;
            result.input_tokens = message.at("usage").value("input_tokens", 0);
            result.output_tokens = message.at("usage").value("output_tokens", 0);
            return result;
        }
        throw ApiError(502, "The AI returned an empty schedule description");
    } catch (const json::exception&) {
        throw ApiError(502, "The AI returned an invalid schedule description");
    } catch (const ApiError&) {
        throw;
    } catch (const std::exception&) {
        throw ApiError(503, "AI schedule parsing is temporarily unavailable");
    }
}

json Integrations::rating(const std::string& name) {
    {
        std::lock_guard guard(mutex);
        if (auto it = professor_cache.find(name); it != professor_cache.end()) return it->second;
    }
    auto normalized = name;
    if (const auto comma = name.find(','); comma != std::string::npos) {
        normalized = std::string(scheduler::trim(std::string_view(name).substr(comma + 1))) + " " +
                     std::string(scheduler::trim(std::string_view(name).substr(0, comma)));
    }
    try {
        const json query{{"query", teacher_query},
            {"variables", {{"query", {{"text", normalized}, {"schoolID", "U2Nob29sLTY2OA=="}}}}}};
        const auto response = HttpSession().request("https://www.ratemyprofessors.com/graphql",
            {"Authorization: Basic dGVzdDp0ZXN0", "Content-Type: application/json"}, query.dump(), 5, false);
        if (response.status != 200) return nullptr;
        const auto parsed = json::parse(response.body);
        const auto& edges = parsed.at("data").at("newSearch").at("teachers").at("edges");
        json result = nullptr;
        if (!edges.empty()) {
            const auto& node = edges.front().at("node");
            result = {{"avg_rating", node.at("avgRating")}, {"num_ratings", node.at("numRatings")},
                {"would_take_again", node.at("wouldTakeAgainPercent")},
                {"url", "https://www.ratemyprofessors.com/professor/" + text(node.at("legacyId"))}};
        }
        std::lock_guard guard(mutex);
        if (professor_cache.size() < 4096) professor_cache[name] = result;
        return result;
    } catch (...) {
        return nullptr;
    }
}

json Integrations::ratings(const std::vector<std::string>& names) {
    if (names.size() > 32) throw ApiError(422, "At most 32 instructor names can be looked up at once");
    json values = json::object();
    constexpr std::size_t batch_size = 6;
    for (std::size_t start = 0; start < names.size(); start += batch_size) {
        std::vector<std::pair<std::string, std::future<json>>> pending;
        for (std::size_t index = start; index < std::min(start + batch_size, names.size()); ++index) {
            const auto& name = names[index];
            if (!scheduler::trim(name).empty() && name != "Staff TBA")
                pending.emplace_back(name, std::async(std::launch::async, &Integrations::rating, this, name));
        }
        for (auto& [name, future] : pending) values[name] = future.get();
    }
    return values;
}

json Integrations::prerequisite(const std::string& raw) {
    const auto key = scheduler::ascii_upper(scheduler::trim(raw));
    {
        std::lock_guard guard(mutex);
        if (auto it = prerequisite_cache.find(key); it != prerequisite_cache.end()) return it->second;
    }
    json result = nullptr;
    try {
        const auto response = HttpSession().request("https://catalog.njit.edu/search/?P=" + url_encode(key),
            {"User-Agent: Mozilla/5.0"}, {}, 8);
        if (response.status == 200) {
            static const std::regex start("Prerequisites?:\\s*", std::regex_constants::icase);
            static const std::regex end("<br|</p|<div", std::regex_constants::icase);
            static const std::regex tags("<[^>]+>"), whitespace("\\s+"), sentence("\\.\\s+[A-Z]");
            std::smatch match;
            if (std::regex_search(response.body, match, start)) {
                auto value = response.body.substr(match.position() + match.length(), 4096);
                if (std::regex_search(value, match, end)) value.resize(match.position());
                value = std::regex_replace(std::regex_replace(value, tags, " "), whitespace, " ");
                if (std::regex_search(value, match, sentence)) value.resize(match.position());
                const auto cleaned = scheduler::trim(value);
                if (cleaned.size() > 3) result = std::string(cleaned);
            }
        }
    } catch (...) {
    }
    std::lock_guard guard(mutex);
    if (prerequisite_cache.size() < 4096) prerequisite_cache[key] = result;
    return result;
}

}  // namespace njit
