#pragma once

#include "catalog_data.hpp"

#include <mutex>

namespace njit {

struct AiResult {
    json constraints;
    std::string confidence;
    std::string model;
    int input_tokens = 0;
    int output_tokens = 0;
};

AiResult resolve_intent(const json& extracted, const CatalogData& catalog, const json& registry);

class Integrations {
public:
    explicit Integrations(std::filesystem::path data_dir) : data_dir(std::move(data_dir)) {}
    AiResult interpret(const std::string& prompt, const CatalogData& catalog) const;
    json ratings(const std::vector<std::string>& names);
    json prerequisite(const std::string& key);

private:
    json rating(const std::string& name);

    const std::filesystem::path data_dir;
    std::mutex mutex;
    std::unordered_map<std::string, json> professor_cache;
    std::unordered_map<std::string, json> prerequisite_cache;
};

}  // namespace njit
