#pragma once
#include "model.hpp"
#include <atomic>
#include <filesystem>
namespace tp {
struct Poll { std::vector<Trade> history; std::vector<Order> current; };
class Api {
    std::string key_;
    const std::atomic<bool>& stop_;
public:
    Api(std::string key,const std::atomic<bool>& stop):key_(std::move(key)),stop_(stop){}
    std::string account();
    Poll poll();
    std::map<std::int64_t,std::string> items(const std::vector<std::int64_t>& ids);
};
std::string readKey(const std::filesystem::path&);
void saveKey(const std::filesystem::path&,const std::string&);
Time now();
std::string utc(Time t);
std::string money(Coin x);
}
