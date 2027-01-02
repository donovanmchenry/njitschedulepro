#pragma once

#include "common.hpp"

#include <map>
#include <set>

namespace njit {

struct CatalogData {
    explicit CatalogData(std::vector<scheduler::CatalogOffering> rows, json metadata = json::object());
    std::string schedule_response(const scheduler::Result& result) const;

    std::vector<scheduler::CatalogOffering> rows;
    std::vector<json> offerings;
    std::vector<std::string> offering_json;
    std::map<std::string, std::vector<std::size_t>> by_course;
    std::unordered_map<std::string, std::size_t> by_crn;
    std::set<std::string> terms;
    std::string version;
    json metadata;
    json summaries = json::array();
    std::unordered_map<std::string, std::string> subject_json;
    std::string index_json;
    std::unique_ptr<const scheduler::CatalogIndex> index;
};

json public_offering(const scheduler::CatalogOffering& row);
json public_section(const scheduler::CatalogOffering& row);
scheduler::CatalogRequest solve_request(const json& payload, const CatalogData& data);
std::shared_ptr<const CatalogData> local_catalog(const std::filesystem::path& directory);
std::shared_ptr<const CatalogData> remote_catalog(const std::string& revision);
std::string lower(std::string_view value);

}  // namespace njit
