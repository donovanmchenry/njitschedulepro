#pragma once

#include "common.hpp"

namespace njit {

class Limits {
public:
    Limits();
    ~Limits();
    void solve(const std::string& address);
    json ai(const std::string& address);
    json usage(const std::string& address);
    json stats();
    json health();
    void tokens(int input, int output);

private:
    struct Store;
    std::unique_ptr<Store> store;
};

}  // namespace njit
