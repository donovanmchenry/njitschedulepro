#pragma once

#include "common.hpp"

namespace njit {

const json& schedule_offerings(const json& schedule);
std::string export_csv(const json& schedule);
std::string export_ics(const json& schedule, std::string start, std::string end);

}  // namespace njit
