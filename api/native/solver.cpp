#include "solver.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <queue>
#include <set>
#include <stdexcept>
#include <utility>

namespace scheduler {

WeekMask meeting_mask(const std::vector<Meeting>& meetings) {
    WeekMask words{};
    for (const auto& [start, end] : meetings) {
        if (start < 0 || start >= minutes_per_week || end < start || end > minutes_per_week ||
            end > (start / minutes_per_day + 1) * minutes_per_day) {
            throw std::invalid_argument("Meeting is outside its day");
        }
        for (int minute = start; minute < end;) {
            const int offset = minute % word_bits;
            const int width = std::min(end - minute, word_bits - offset);
            words[minute / word_bits] |= (UINT64_MAX >> (word_bits - width)) << offset;
            minute += width;
        }
    }
    return words;
}

Section::Section(std::vector<Meeting> meetings, double credits, double seats, int crn_remainder)
    : meetings(std::move(meetings)), credits(credits), seats(seats), crn_remainder(crn_remainder) {
    if (this->meetings.empty()) {
        return;
    }
    const auto mask = meeting_mask(this->meetings);
    for (std::size_t index = 0; index < mask.size(); ++index) {
        if (mask[index] != 0) {
            words.push_back({index, mask[index]});
        }
    }
}

bool Section::overlaps(const WeekMask& occupied) const {
    for (const auto& [index, mask] : words) {
        if ((occupied[index] & mask) != 0) {
            return true;
        }
    }
    return false;
}

namespace {

struct Score {
    double credits = 0;
    double instructor_bonus = 0;
    double seats = 0;
    double delivery_bonus = 0;
    double outside_minutes = 0;
    int crn_remainder = 0;

    Score with(const Section& section, const Candidate& candidate) const {
        return {
            credits + section.credits,
            instructor_bonus + candidate.instructor_bonus,
            seats + section.seats,
            delivery_bonus + candidate.delivery_bonus,
            outside_minutes + candidate.outside_minutes,
            (crn_remainder + section.crn_remainder) % 1000,
        };
    }
};

struct Better {
    bool operator()(const Schedule& left, const Schedule& right) const {
        if (left.score != right.score) {
            return left.score < right.score;
        }
        return left.order < right.order;
    }
};

struct CreditBounds {
    double min = 0;
    double max = 0;
    double max_abs = 0;
};

class Search {
public:
    Search(const std::vector<Section>& sections, const Request& request)
        : sections(sections), request(request), used_courses(request.courses.size()), courses(request.required) {
        for (CourseId course : courses) {
            used_courses.at(course) = true;
        }
    }

    Result run() {
        if (request.max_results == 0) {
            return result;
        }
        for (const auto& candidate : request.pinned) {
            const SectionId id = candidate.id;
            if (sections.at(id).overlaps(occupied)) {
                return result;
            }
            toggle(id);
            current.push_back(id);
            pinned_score = pinned_score.with(sections.at(id), candidate);
            pinned_abs_credits += std::abs(sections.at(id).credits);
        }
        choose_group(0);

        result.schedules.reserve(best.size());
        while (!best.empty()) {
            result.schedules.push_back(best.top());
            best.pop();
        }
        std::reverse(result.schedules.begin(), result.schedules.end());
        return std::move(result);
    }

private:
    static constexpr std::size_t max_search_depth = 512;

    const std::vector<Section>& sections;
    const Request& request;
    Result result;
    WeekMask occupied{};
    std::vector<bool> used_courses;
    std::vector<CourseId> courses;
    std::vector<SectionId> current;
    std::vector<Meeting> meetings;
    std::vector<CourseId> ordered_courses;
    std::vector<CreditBounds> remaining_credits;
    Score pinned_score;
    double pinned_abs_credits = 0;
    double credit_rounding_margin = 0;
    std::priority_queue<Schedule, std::vector<Schedule>, Better> best;
    std::set<std::vector<SectionId>> retained;
    std::set<std::vector<SectionId>> evaluated;
    std::size_t order = 0;

    bool visit() {
        if (result.nodes_visited == request.node_budget) {
            result.complete = false;
            return false;
        }
        ++result.nodes_visited;
        return true;
    }

    void toggle(SectionId id) {
        // The section was checked for overlap before insertion, so XOR also undoes it.
        for (const auto& [index, mask] : sections.at(id).words) {
            occupied[index] ^= mask;
        }
    }

    void choose_group(std::size_t group_index) {
        if (group_index == request.groups.size()) {
            search_sections();
            return;
        }
        const auto& group = request.groups[group_index];
        std::vector<CourseId> eligible;
        for (CourseId id : group.eligible) {
            if (!used_courses.at(id) && !request.courses.at(id).empty()) {
                eligible.push_back(id);
            }
        }
        choose_courses(group_index, eligible, 0, group.choose);
    }

    void choose_courses(std::size_t group_index, const std::vector<CourseId>& eligible,
                        std::size_t first, std::size_t remaining) {
        if (remaining == 0) {
            choose_group(group_index + 1);
            return;
        }
        for (std::size_t index = first; eligible.size() - index >= remaining; ++index) {
            if (!visit()) {
                return;
            }
            const CourseId course = eligible[index];
            used_courses[course] = true;
            courses.push_back(course);
            choose_courses(group_index, eligible, index + 1, remaining - 1);
            courses.pop_back();
            used_courses[course] = false;
            if (!result.complete) {
                return;
            }
        }
    }

    void search_sections() {
        ordered_courses = courses;
        std::stable_sort(ordered_courses.begin(), ordered_courses.end(), [this](auto a, auto b) {
            return request.courses.at(a).size() < request.courses.at(b).size();
        });
        remaining_credits.assign(ordered_courses.size() + 1, {});
        if (request.min_credits || request.max_credits) {
            for (std::size_t index = ordered_courses.size(); index > 0; --index) {
                const auto& candidates = request.courses.at(ordered_courses[index - 1]);
                if (candidates.empty()) {
                    return;
                }
                const auto credit = [this](const Candidate& candidate) {
                    return sections.at(candidate.id).credits;
                };
                const auto [low, high] = std::minmax_element(
                    candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) { return credit(a) < credit(b); });
                const double minimum = credit(*low);
                const double maximum = credit(*high);
                const auto& suffix = remaining_credits[index];
                remaining_credits[index - 1] = {
                    suffix.min + minimum,
                    suffix.max + maximum,
                    suffix.max_abs + std::max(std::abs(minimum), std::abs(maximum)),
                };
            }
            // Partial and suffix sums use different addition orders. Prune only beyond
            // a conservative rounding margin and apply the actual limits at each leaf.
            const auto terms = ordered_courses.size() + request.pinned.size() + 1;
            credit_rounding_margin = 4 * std::numeric_limits<double>::epsilon() * terms *
                                     (remaining_credits.front().max_abs + pinned_abs_credits);
        }
        place_section(0, pinned_score);
    }

    void place_section(std::size_t index, Score score) {
        if (index == ordered_courses.size()) {
            evaluate(score);
            return;
        }
        const auto& suffix = remaining_credits[index];
        if ((request.min_credits &&
             score.credits + suffix.max + credit_rounding_margin < *request.min_credits) ||
            (request.max_credits &&
             score.credits + suffix.min - credit_rounding_margin > *request.max_credits)) {
            return;
        }

        for (const auto& candidate : request.courses.at(ordered_courses[index])) {
            const SectionId id = candidate.id;
            if (!visit()) {
                return;
            }
            if (sections.at(id).overlaps(occupied)) {
                continue;
            }
            toggle(id);
            current.push_back(id);
            place_section(index + 1, score.with(sections.at(id), candidate));
            current.pop_back();
            toggle(id);
            if (!result.complete) {
                return;
            }
        }
    }

    void evaluate(Score score) {
        if ((request.min_credits && score.credits < *request.min_credits) ||
            (request.max_credits && score.credits > *request.max_credits)) {
            return;
        }

        meetings.clear();
        for (SectionId id : current) {
            const auto& section_meetings = sections.at(id).meetings;
            meetings.insert(meetings.end(), section_meetings.begin(), section_meetings.end());
        }
        std::sort(meetings.begin(), meetings.end());
        double gaps = 0;
        for (std::size_t index = 1; index < meetings.size(); ++index) {
            const auto& previous = meetings[index - 1];
            const auto& next = meetings[index];
            if (previous[0] / minutes_per_day != next[0] / minutes_per_day) {
                continue;
            }
            const int gap = next[0] - previous[1];
            if (request.max_gap && gap > *request.max_gap) {
                return;
            }
            gaps += std::max(0, gap);
        }

        const double value = gaps * 1000 - score.instructor_bonus - score.seats -
                             score.delivery_bonus + score.outside_minutes * 10 +
                             score.crn_remainder * 0.001;
        if (request.candidate_limit != 0 || best.size() < request.max_results ||
            value < best.top().score) {
            retain(value, score.credits);
        }
    }

    void retain(double score, double credits) {
        auto signature = current;
        std::sort(signature.begin(), signature.end());
        if (request.candidate_limit != 0 && !evaluated.insert(signature).second) {
            return;
        }
        const bool competitive = best.size() < request.max_results || score < best.top().score;
        if (competitive && retained.insert(signature).second) {
            if (best.size() == request.max_results) {
                auto evicted = best.top().sections;
                std::sort(evicted.begin(), evicted.end());
                retained.erase(evicted);
                best.pop();
            }
            best.push({current, credits, score, order++});
        }
        if (request.candidate_limit != 0 && evaluated.size() == request.candidate_limit) {
            result.complete = false;
        }
    }

public:
    static Result solve(const std::vector<Section>& sections, const Request& request) {
        // Bound recursion independently of the candidate budget. Each group adds a
        // stack frame in addition to the course choices it makes.
        std::size_t depth = request.required.size();
        for (const auto& group : request.groups) {
            if (depth > max_search_depth || group.choose >= max_search_depth - depth) {
                return {{}, 0, false};
            }
            depth += group.choose + 1;
        }
        if (depth > max_search_depth) {
            return {{}, 0, false};
        }
        return Search(sections, request).run();
    }
};

}  // namespace

Result solve(const std::vector<Section>& sections, const Request& request) {
    return Search::solve(sections, request);
}

}  // namespace scheduler
