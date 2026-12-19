#pragma once
#include "model.hpp"
#include <filesystem>
#ifdef _WIN32
#include <windows.h>
#include <winsqlite3.h>
#else
#include <sqlite3.h>
#endif

namespace tp {
class Store {
    sqlite3* db{};
public:
    explicit Store(const std::filesystem::path& path);
    ~Store();
    Store(const Store&)=delete;
    Store& operator=(const Store&)=delete;
    void exec(const char* sql);
    std::string meta(const std::string& key);
    void setMeta(const std::string& key,const std::string& val);
    std::vector<Mode> modes();
    void mode(Time at,bool enabled);
    void resumeContinuous(Time at);
    std::vector<Trade> trades();
    std::vector<Order> orders();
    std::map<std::int64_t,std::string> names();
    void item(std::int64_t id,const std::string& name);

    void ingest(const std::vector<Trade>& history,const std::vector<Order>& current,Time now);
    void overrideTrade(const std::string& key,int val);
    void setDeleted(const std::string& key,bool deleted,Time at);
    void overrideOrder(const std::string& key,int val,Coin cancelled);
    void exportCsv(const std::filesystem::path& dir);
};
}
