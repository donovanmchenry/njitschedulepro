#include "catalog_data.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <iostream>
#include <libxml/HTMLparser.h>
#include <map>
#include <random>
#include <regex>
#include <thread>
#include <unordered_set>
#include <zlib.h>

namespace njit {
namespace {

constexpr std::string_view registration =
    "https://reg-prod.ec.njit.edu/StudentRegistrationSsb/ssb/";
constexpr auto csv_header =
    "Term,Course,Title,Section,CRN,Days,Times,Location,Status,Max,Now,Instructor,Delivery Mode,Credits,Info,Comments\r\n";

void save(const std::filesystem::path& path, const std::string& bytes) {
    auto temporary = path;
    temporary += ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file.write(bytes.data(), bytes.size());
    }
    std::filesystem::rename(temporary, path);
}

std::string session_id() {
    std::random_device random;
    constexpr std::string_view hex = "0123456789abcdef";
    std::string id;
    for (int i = 0; i < 32; ++i) {
        if (i == 8 || i == 12 || i == 16 || i == 20) id.push_back('-');
        id.push_back(hex[random() % hex.size()]);
    }
    return id;
}

json fetch(const std::string& term) {
    HttpSession session;
    const auto id = session_id();
    const auto request = [&](const std::string& path, std::optional<std::string> body = std::nullopt) {
        for (int retry = 0;; ++retry) {
            try {
                const auto response = session.request(std::string(registration) + path,
                    {"Content-Type: application/x-www-form-urlencoded"}, body, 60);
                if (response.status == 200) return response.body;
                throw std::runtime_error("NJIT returned HTTP " + std::to_string(response.status));
            } catch (const std::exception&) {
                if (retry >= 2) throw;
                std::this_thread::sleep_for(std::chrono::seconds(3 * (retry + 1)));
            }
        }
    };

    request("term/termSelection?mode=search");
    const auto accepted = json::parse(request("term/search?mode=search", "term=" + term + "&uniqueSessionId=" + id));
    if (accepted.value("fwdURL", std::string{}).find("classSearch") == std::string::npos) {
        throw std::runtime_error("NJIT did not accept the public class-search semester");
    }
    json sections = json::array();
    std::unordered_set<std::string> unique;
    std::size_t total = 0;
    do {
        const auto page = json::parse(request(
            "searchResults/searchResults?txt_term=" + term + "&startDatepicker=&endDatepicker=" +
            "&pageOffset=" + std::to_string(sections.size()) + "&pageMaxSize=500&sortColumn=subjectDescription" +
            "&sortDirection=asc&uniqueSessionId=" + id));
        const auto remaining = page.value("totalCount", 0);
        if (!page.value("success", false) || !page.contains("data") || !page["data"].is_array() ||
            page["data"].empty() || remaining < 1 || remaining > 100000 ||
            (total != 0 && static_cast<std::size_t>(remaining) != total)) {
            throw std::runtime_error("NJIT changed or truncated the registration result");
        }
        total = remaining;
        for (const auto& item : page["data"]) {
            const auto crn = text(item.value("courseReferenceNumber", json(nullptr)));
            if (text(item.at("term")) != term || crn.empty() || !unique.insert(crn).second) {
                throw std::runtime_error("NJIT returned an unexpected semester or duplicate CRN");
            }
            sections.push_back(item);
        }
        if (sections.size() > total) throw std::runtime_error("NJIT returned excess sections");
        std::cout << "Downloaded " << sections.size() << '/' << total << ' ' << term << " sections\n";
    } while (sections.size() < total);
    return sections;
}

std::string utf8(unsigned int value) {
    if (value == 0 || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return "\xef\xbf\xbd";
    if (value < 0x80) return std::string(1, static_cast<char>(value));
    std::string tail;
    while (value >= 64) {
        tail.insert(tail.begin(), static_cast<char>(0x80 | (value & 0x3f)));
        value >>= 6;
        if ((tail.size() == 1 && value < 32) || (tail.size() == 2 && value < 16) ||
            (tail.size() == 3 && value < 8)) {
            constexpr std::array prefixes{0xc0, 0xe0, 0xf0};
            return static_cast<char>(prefixes[tail.size() - 1] | value) + tail;
        }
    }
    return static_cast<char>(0xc0 | value) + tail;
}

std::string unescape(std::string_view value) {
    std::string decoded;
    while (!value.empty()) {
        const auto position = value.find('&');
        if (position == value.npos) {
            decoded += value;
            break;
        }
        decoded += value.substr(0, position);
        value.remove_prefix(position);
        const auto end = value.find(';');
        if (end != value.npos && end > 1 && end < 25) {
            auto entity = std::string(value.substr(1, end - 1));
            unsigned code = 0;
            bool valid = false;
            if (entity.starts_with('#')) {
                const auto hexadecimal = entity.starts_with("#x") || entity.starts_with("#X");
                const auto [rest, error] = std::from_chars(entity.data() + (hexadecimal ? 2 : 1),
                    entity.data() + entity.size(), code, hexadecimal ? 16 : 10);
                valid = error == std::errc{} && rest == entity.data() + entity.size();
            } else if (entity == "apos") {
                code = 39;
                valid = true;
            } else if (const auto* record = htmlEntityLookup(reinterpret_cast<const xmlChar*>(entity.c_str()))) {
                code = record->value;
                valid = true;
            }
            if (valid) {
                decoded += utf8(code);
                value.remove_prefix(end + 1);
                continue;
            }
        }
        decoded += '&';
        value.remove_prefix(1);
    }
    return decoded;
}

std::string clock(const json& raw) {
    const auto value = text(raw);
    if (value.empty()) return {};
    if (value.size() != 4 || value.find_first_not_of("0123456789") != value.npos) {
        throw std::runtime_error("Unexpected registration clock format");
    }
    const auto hour = std::stoi(value.substr(0, 2)), minute = std::stoi(value.substr(2));
    if (hour > 23 || minute > 59) throw std::runtime_error("Invalid registration clock");
    return ampm(hour * 60 + minute);
}

std::string scalar(const json& item, const char* key) {
    return text(item.value(key, json(nullptr)));
}

std::vector<std::string> convert(const json& section) {
    constexpr std::array day_keys{"monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday"};
    constexpr std::string_view codes = "MTWRFSU";
    std::vector<std::string> output;
    auto faculty = std::string{};
    for (const auto& individual : section.value("faculty", json::array())) {
        if (!faculty.empty()) faculty += "; ";
        faculty += text(individual.at("displayName"));
    }
    auto delivery = scalar(section, "instructionalMethodDescription");
    if (delivery.empty()) {
        for (const auto& item : section.value("sectionAttributes", json::array())) {
            auto candidate = text(item.at("description"));
            const auto normalized = scheduler::ascii_lower(candidate);
            if (normalized.find("face") != normalized.npos || normalized.find("online") != normalized.npos ||
                normalized.find("hybrid") != normalized.npos || normalized.find("async") != normalized.npos ||
                normalized.find("distance") != normalized.npos) {
                delivery = std::move(candidate);
                break;
            }
        }
    }
    auto meetings = section.value("meetingsFaculty", json::array());
    if (meetings.empty()) meetings.push_back({{"meetingTime", json::object()}});
    for (const auto& block : meetings) {
        const auto& meeting = block.at("meetingTime");
        auto days = std::string{};
        for (std::size_t i = 0; i < day_keys.size(); ++i) {
            if (meeting.value(day_keys[i], false)) days += codes[i];
        }
        const auto start = clock(meeting.value("beginTime", json(nullptr)));
        const auto end = clock(meeting.value("endTime", json(nullptr)));
        const auto room = scalar(meeting, "room"), building = scalar(meeting, "building");
        const auto credit_hours = scalar(section, "creditHours");
        const std::array<std::string, 16> fields{{
            text(section.at("term")), text(section.at("subject")) + " " + text(section.at("courseNumber")),
            unescape(text(section.at("courseTitle"))), text(section.at("sequenceNumber")),
            text(section.at("courseReferenceNumber")), days, start.empty() || end.empty() ? "" : start + " - " + end,
            building + (!building.empty() && !room.empty() ? " " : "") + room,
            section.at("openSection").get<bool>() ? "Open" : "Closed", scalar(section, "maximumEnrollment"),
            scalar(section, "enrollment"), faculty, delivery,
            credit_hours.empty() ? scalar(section, "creditHourLow") : credit_hours, "", "",
        }};
        std::string row;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i) row += ',';
            row += scheduler::csv_field(fields[i]);
        }
        output.push_back(std::move(row) + "\r\n");
    }
    return output;
}

void append_archived(std::string& output, const scheduler::CatalogOffering& offering) {
    constexpr std::string_view codes = "MTWRFSU";
    const auto emit = [&](std::string days, std::string times, std::string location) {
        const std::array<std::string, 16> fields{
            offering.term.value_or(""), offering.course, offering.title, offering.section, offering.crn,
            std::move(days), std::move(times), std::move(location), offering.status,
            offering.capacity ? std::to_string(*offering.capacity) : "",
            offering.enrolled ? std::to_string(*offering.enrolled) : "", offering.instructor.value_or(""),
            offering.delivery, offering.credits ? json(*offering.credits).dump() : "",
            offering.info.value_or(""), offering.comments.value_or(""),
        };
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i) output += ',';
            output += scheduler::csv_field(fields[i]);
        }
        output += "\r\n";
    };
    if (offering.meetings.empty()) emit("", "", "");
    for (const auto& meeting : offering.meetings) {
        emit(std::string(1, codes.at(meeting.day)), ampm(meeting.start) + " - " + ampm(meeting.end),
             meeting.location.value_or(""));
    }
}

std::string gzip(const std::string& bytes) {
    z_stream stream{};
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        throw std::runtime_error("Could not initialize gzip");
    }
    auto cleanup = std::unique_ptr<z_stream, decltype(&deflateEnd)>(&stream, deflateEnd);
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(bytes.data()));
    stream.avail_in = static_cast<uInt>(bytes.size());
    std::array<unsigned char, 16384> buffer{};
    std::string output;
    int status;
    do {
        stream.next_out = buffer.data();
        stream.avail_out = buffer.size();
        status = deflate(&stream, Z_FINISH);
        if (status != Z_OK && status != Z_STREAM_END) throw std::runtime_error("Could not compress catalog");
        output.append(reinterpret_cast<const char*>(buffer.data()), buffer.size() - stream.avail_out);
    } while (status != Z_STREAM_END);
    return output;
}

const std::regex subject_format("^[A-Z][A-Z0-9]{1,11}$");

void write_assets(const std::filesystem::path& assets, const std::string& full, const CatalogData& data) {
    for (const auto& [subject, body] : data.subject_json) {
        if (!std::regex_match(subject, subject_format)) throw std::runtime_error("Invalid asset subject");
    }
    std::filesystem::create_directories(assets / "subjects");
    for (const auto& [subject, body] : data.subject_json) {
        save(assets / "subjects" / (subject + ".json"), body + "\n");
    }
    save(assets / "catalog.csv.gz", gzip(full));
    save(assets / "index.json", data.index_json + "\n");
    for (const auto& entry : std::filesystem::directory_iterator(assets / "subjects")) {
        if (entry.path().extension() == ".json" && !data.subject_json.contains(entry.path().stem().string()))
            std::filesystem::remove(entry.path());
    }
}

void build_assets(const std::string& term, const std::filesystem::path& directory,
                  const std::filesystem::path& assets) {
    std::vector<std::filesystem::path> paths;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file() && entry.path().extension() == ".csv") paths.push_back(entry.path());
    }
    std::sort(paths.begin(), paths.end());
    std::string full(csv_header);
    std::vector<std::string> contents;
    for (const auto& path : paths) {
        auto input = read_file(path);
        std::string_view view(input);
        if (view.starts_with("\xef\xbb\xbf")) view.remove_prefix(3);
        const auto end = view.find('\n');
        if (end == view.npos || scheduler::trim(view.substr(0, end)) != scheduler::trim(csv_header)) {
            throw std::runtime_error("Unexpected catalog CSV header");
        }
        const auto rows = scheduler::import_catalog({input}, false, false);
        if (!rows || std::any_of(rows->offerings.begin(), rows->offerings.end(), [&](const auto& row) {
                return row.term != term;
            })) {
            throw std::runtime_error("Refusing to publish a malformed or different semester catalog");
        }
        full.append(view.substr(end + 1));
        if (!full.ends_with('\n')) full += "\r\n";
        contents.push_back(std::move(input));
    }
    auto parsed = scheduler::import_catalog(contents, true, false);
    if (!parsed || parsed->offerings.empty()) throw std::runtime_error("Refusing to publish an empty course catalog");
    write_assets(assets, full, CatalogData(std::move(parsed->offerings)));
}

void publish(const json& sections, const std::string& term, const std::filesystem::path& directory,
             const std::optional<std::filesystem::path>& assets, bool keep_archive) {
    if (!sections.is_array() || sections.empty()) throw std::runtime_error("Refusing to publish an empty catalog");
    std::unordered_set<std::string> crns;
    std::map<std::string, std::string> subjects;
    for (const auto& section : sections) {
        const auto subject = text(section.at("subject")), crn = text(section.at("courseReferenceNumber"));
        if (!std::regex_match(subject, subject_format) || crn.empty() || text(section.at("term")) != term ||
            !crns.insert(crn).second) {
            throw std::runtime_error("Refusing to publish invalid, duplicate, or mixed-term sections");
        }
        for (const auto& row : convert(section)) subjects[subject] += row;
    }
    if (keep_archive && std::filesystem::is_directory(directory)) {
        // Banner can omit previously archived sections for a closed term. Preserve
        // their meeting records while using the latest source for matching CRNs.
        std::vector<std::filesystem::path> paths;
        for (const auto& entry : std::filesystem::directory_iterator(directory)) {
            if (entry.is_regular_file() && entry.path().extension() == ".csv" &&
                entry.path().filename().string().starts_with("Course_Schedule_" + term + "_")) {
                paths.push_back(entry.path());
            }
        }
        std::sort(paths.begin(), paths.end());
        std::vector<std::string> files;
        for (const auto& path : paths) files.push_back(read_file(path));
        const auto archive = scheduler::import_catalog(files, true, false);
        if (!archive) throw std::runtime_error("Cannot preserve unreadable semester archive");
        for (const auto& row : archive->offerings) {
            if (row.term != term) throw std::runtime_error("Archive contains a different semester");
            if (crns.insert(row.crn).second) {
                const auto subject = row.course.substr(0, row.course.find(' '));
                if (!std::regex_match(subject, subject_format)) throw std::runtime_error("Invalid archived subject");
                append_archived(subjects[subject], row);
            }
        }
    }
    std::string full(csv_header);
    for (const auto& [subject, rows] : subjects) full += rows;
    auto parsed = scheduler::import_catalog({full}, true, false);
    if (!parsed || parsed->offerings.size() != crns.size()) {
        throw std::runtime_error("Generated CSV did not round-trip through the catalog importer");
    }

    std::filesystem::create_directories(directory);
    std::set<std::filesystem::path> current;
    for (const auto& [subject, rows] : subjects) {
        auto path = directory / ("Course_Schedule_" + term + "_" + subject + "_Registration.csv");
        current.insert(path.filename());
        save(path, std::string(csv_header) + rows);
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.is_regular_file() && entry.path().extension() == ".csv" &&
            entry.path().filename().string().starts_with("Course_Schedule_" + term + "_") &&
            !current.contains(entry.path().filename())) {
            std::filesystem::remove(entry.path());
        }
    }
    save(directory / "_update_metadata.txt", "Last Updated: " + utc_now() + "\nTerm: " + term +
        "\nSections: " + std::to_string(crns.size()) + "\nSubjects: " + std::to_string(subjects.size()) +
        "\nUpdate Method: NJIT public registration search API\n");

    if (assets) {
        write_assets(*assets, full, CatalogData(std::move(parsed->offerings)));
    }
    std::cout << "Published " << crns.size() << " sections across " << subjects.size() << " subjects\n";
}
}  // namespace
}  // namespace njit

int main(int argc, char** argv) {
    try {
        std::string term, directory = "courseschedules", input;
        std::optional<std::filesystem::path> assets;
        bool from_csv = false, keep_archive = false;
        for (int i = 1; i < argc; ++i) {
            const std::string key = argv[i];
            if (key == "--from-csv") {
                from_csv = true;
                continue;
            }
            if (key == "--keep-archive") {
                keep_archive = true;
                continue;
            }
            if (i + 1 >= argc) throw std::runtime_error("Missing value for " + key);
            const std::string value = argv[++i];
            if (key == "--term") term = value;
            else if (key == "--catalog-dir") directory = value;
            else if (key == "--assets-dir") assets = value;
            else if (key == "--input-json") input = value;
            else throw std::runtime_error("Unknown argument " + key);
        }
        if (term.size() != 6 || term.find_first_not_of("0123456789") != term.npos) {
            throw std::runtime_error("--term must be a six-digit Banner code");
        }
        if (assets && std::filesystem::weakly_canonical(directory) == std::filesystem::weakly_canonical(*assets)) {
            throw std::runtime_error("Catalog and asset directories must differ");
        }
        if (from_csv) {
            if (!assets || !input.empty()) throw std::runtime_error("--from-csv requires --assets-dir");
            njit::build_assets(term, directory, *assets);
            return 0;
        }
        const auto sections = input.empty() ? njit::fetch(term) : njit::json::parse(njit::read_file(input));
        njit::publish(sections, term, directory, assets, keep_archive);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Could not publish the registration catalog: " << error.what() << '\n';
        return 1;
    }
}
