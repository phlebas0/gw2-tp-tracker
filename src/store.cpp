#include "store.hpp"
#include <fstream>
#include <stdexcept>
#include <set>
namespace tp {
namespace {
struct Stmt {
    sqlite3* db; sqlite3_stmt* st{};
    Stmt(sqlite3* d,const char* sql):db(d) {
        if(sqlite3_prepare_v2(d,sql,-1,&st,nullptr)!=SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(d));
    }
    ~Stmt(){sqlite3_finalize(st);}
    void check(int code){if(code!=SQLITE_OK)throw std::runtime_error(sqlite3_errmsg(db));}
    void bind(int n,Coin x){check(sqlite3_bind_int64(st,n,x));}
    void bind(int n,const std::string& s){check(sqlite3_bind_text(st,n,s.c_str(),-1,SQLITE_TRANSIENT));}
    bool row(){int rc=sqlite3_step(st);if(rc==SQLITE_ROW)return true;if(rc==SQLITE_DONE)return false;throw std::runtime_error(sqlite3_errmsg(db));}
    void run(){if(row())throw std::runtime_error("Unexpected SQL row");check(sqlite3_reset(st));check(sqlite3_clear_bindings(st));}
    Coin num(int i){return sqlite3_column_int64(st,i);}
    std::string str(int i){auto s=sqlite3_column_text(st,i);return s?reinterpret_cast<const char*>(s):"";}
};
std::string csv(std::string s) {

    if(!s.empty() && (s[0]=='='||s[0]=='+'||s[0]=='-'||s[0]=='@'))s="'"+s;
    std::string out="\"";for(char c:s){if(c=='"')out+='"';out+=c;}return out+'"';
}
}
Store::Store(const std::filesystem::path& path) {
    if(sqlite3_open(path.u8string().c_str(),&db)!=SQLITE_OK){
        std::string e=db?sqlite3_errmsg(db):"Cannot open database";if(db)sqlite3_close(db);db=nullptr;throw std::runtime_error(e);
    }
    try{
        sqlite3_busy_timeout(db,3000);
        int version=0;{Stmt q(db,"PRAGMA user_version");if(q.row())version=int(q.num(0));}
        if(version>2)throw std::runtime_error("Update TP Tracker to open this database.");
        if(version==1){
            auto backup=path;backup+=".pre-v2.bak";
            for(int i=1;std::filesystem::exists(backup);++i){backup=path;backup+=".pre-v2-"+std::to_string(i)+".bak";}
            sqlite3* dest=nullptr;
            int open=sqlite3_open(backup.u8string().c_str(),&dest);
            if(open!=SQLITE_OK){if(dest)sqlite3_close(dest);throw std::runtime_error("Can't back up the database.");}
            auto* copy=sqlite3_backup_init(dest,"main",db,"main");
            int step=copy?sqlite3_backup_step(copy,-1):SQLITE_ERROR;
            int finish=copy?sqlite3_backup_finish(copy):SQLITE_ERROR;
            sqlite3_close(dest);
            if(step!=SQLITE_DONE||finish!=SQLITE_OK){
                std::filesystem::remove(backup);
                throw std::runtime_error("Database backup failed. Update cancelled.");
            }
        }
        exec("PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;");
        exec("BEGIN IMMEDIATE");
        try{
            exec(R"SQL(
CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY,value TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS tracking_state(at INTEGER PRIMARY KEY,enabled INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS trades(key TEXT PRIMARY KEY,id INTEGER,item INTEGER,side INTEGER,price INTEGER,qty INTEGER,created INTEGER,purchased INTEGER,override_include INTEGER DEFAULT -1);
CREATE TABLE IF NOT EXISTS orders(key TEXT PRIMARY KEY,id INTEGER,item INTEGER,side INTEGER,price INTEGER,remaining INTEGER,max_remaining INTEGER,matched INTEGER,cancelled INTEGER,created INTEGER,first_seen INTEGER,last_seen INTEGER,missing_since INTEGER,missing_polls INTEGER,override_include INTEGER DEFAULT -1,cancel_override INTEGER DEFAULT -1,status TEXT);
CREATE TABLE IF NOT EXISTS order_events(seq INTEGER PRIMARY KEY,order_key TEXT,observed_at INTEGER,remaining INTEGER,matched INTEGER,cancelled INTEGER,status TEXT);
CREATE TABLE IF NOT EXISTS items(id INTEGER PRIMARY KEY,name TEXT);
CREATE TABLE IF NOT EXISTS deleted_trades(key TEXT PRIMARY KEY,deleted_at INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS trades_time ON trades(purchased);
PRAGMA user_version=2;
)SQL");
            exec("COMMIT");
        }catch(...){exec("ROLLBACK");throw;}
    }catch(...){sqlite3_close(db);db=nullptr;throw;}
}
Store::~Store(){if(db)sqlite3_close(db);}
void Store::exec(const char* sql){char* e=nullptr; if(sqlite3_exec(db,sql,nullptr,nullptr,&e)!=SQLITE_OK){std::string msg=e?e:"SQL error";sqlite3_free(e);throw std::runtime_error(msg);}}
std::string Store::meta(const std::string& key){Stmt s(db,"SELECT value FROM meta WHERE key=?");s.bind(1,key);return s.row()?s.str(0):"";}
void Store::setMeta(const std::string& k,const std::string& v){Stmt s(db,"INSERT OR REPLACE INTO meta VALUES (?,?)");s.bind(1,k);s.bind(2,v);s.run();}
std::vector<Mode> Store::modes(){Stmt s(db,"SELECT at,enabled FROM tracking_state ORDER BY at");std::vector<Mode> v;while(s.row())v.push_back({s.num(0),s.num(1)!=0});return v;}
void Store::mode(Time at,bool enabled){Stmt s(db,"INSERT OR REPLACE INTO tracking_state VALUES (?,?)");s.bind(1,at);s.bind(2,enabled?1:0);s.run();}
void Store::resumeContinuous(Time at){auto prior=modes();if(!prior.empty()&&!prior.back().enabled)mode(std::max(at,prior.back().at+1),true);}
std::vector<Trade> Store::trades(){Stmt s(db,"SELECT t.key,t.id,t.item,t.side,t.price,t.qty,t.created,t.purchased,t.override_include,EXISTS(SELECT 1 FROM deleted_trades d WHERE d.key=t.key) FROM trades t ORDER BY t.purchased,t.id,t.key");std::vector<Trade> v;while(s.row())v.push_back({s.str(0),s.num(1),s.num(2),static_cast<Side>(s.num(3)),s.num(4),s.num(5),s.num(6),s.num(7),int(s.num(8)),s.num(9)!=0});return v;}
std::vector<Order> Store::orders(){
    Stmt s(db,"SELECT key,id,item,side,price,remaining,max_remaining,matched,cancelled,created,first_seen,last_seen,missing_since,missing_polls,override_include,cancel_override,status FROM orders ORDER BY last_seen DESC,key");
    std::vector<Order> v;while(s.row())v.push_back({s.str(0),s.num(1),s.num(2),static_cast<Side>(s.num(3)),s.num(4),s.num(5),s.num(6),s.num(7),s.num(8),s.num(9),s.num(10),s.num(11),s.num(12),int(s.num(13)),int(s.num(14)),s.num(15),s.str(16)});return v;
}
std::map<std::int64_t,std::string> Store::names(){Stmt s(db,"SELECT id,name FROM items");std::map<std::int64_t,std::string> v;while(s.row())v[s.num(0)]=s.str(1);return v;}
void Store::item(std::int64_t id,const std::string& name){Stmt s(db,"INSERT OR REPLACE INTO items VALUES (?,?)");s.bind(1,id);s.bind(2,name);s.run();}
void Store::ingest(const std::vector<Trade>& history,const std::vector<Order>& current,Time now){
    exec("BEGIN IMMEDIATE");
    try{
        Stmt ins(db,"INSERT OR IGNORE INTO trades VALUES (?,?,?,?,?,?,?,?, -1)");
        for(auto& t:history){ins.bind(1,t.key);ins.bind(2,t.id);ins.bind(3,t.item);ins.bind(4,t.side);ins.bind(5,t.price);ins.bind(6,t.qty);ins.bind(7,t.created);ins.bind(8,t.purchased);ins.run();}
        auto all=trades();auto ord=orders();
        std::map<std::string,Order> before;for(auto& o:ord)before[o.key]=o;
        reconcile(ord,current,all,now);
        Stmt up(db,"INSERT OR REPLACE INTO orders VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
        Stmt event(db,"INSERT INTO order_events(order_key,observed_at,remaining,matched,cancelled,status) VALUES(?,?,?,?,?,?)");
        for(auto& o:ord) {
            up.bind(1,o.key);up.bind(2,o.id);up.bind(3,o.item);up.bind(4,o.side);up.bind(5,o.price);up.bind(6,o.remaining);
            up.bind(7,o.maxRemaining);up.bind(8,o.matched);up.bind(9,o.cancelled);up.bind(10,o.created);
            up.bind(11,o.firstSeen);up.bind(12,o.lastSeen);up.bind(13,o.missingSince);up.bind(14,o.missingPolls);
            up.bind(15,o.overrideInclude);up.bind(16,o.cancelOverride);up.bind(17,o.status);up.run();
            auto it=before.find(o.key);
            if(it==before.end()||it->second.status!=o.status||it->second.remaining!=o.remaining||it->second.matched!=o.matched||it->second.cancelled!=o.cancelled){
                event.bind(1,o.key);event.bind(2,now);event.bind(3,o.remaining);event.bind(4,o.matched);event.bind(5,o.cancelled);event.bind(6,o.status);event.run();
            }
        }
        setMeta("last_sync",std::to_string(now));exec("COMMIT");
    }catch(...){exec("ROLLBACK");throw;}
}
void Store::overrideTrade(const std::string& key,int val){Stmt s(db,"UPDATE trades SET override_include=? WHERE key=?");s.bind(1,val);s.bind(2,key);s.run();}
void Store::setDeleted(const std::string& key,bool deleted,Time at){
    if(deleted){Stmt s(db,"INSERT OR REPLACE INTO deleted_trades(key,deleted_at) SELECT key,? FROM trades WHERE key=?");s.bind(1,at);s.bind(2,key);s.run();}
    else {Stmt s(db,"DELETE FROM deleted_trades WHERE key=?");s.bind(1,key);s.run();}
}
void Store::overrideOrder(const std::string& key,int val,Coin cancelled){
    Stmt s(db,"UPDATE orders SET override_include=?,cancel_override=? WHERE key=?");s.bind(1,val);s.bind(2,cancelled);s.bind(3,key);s.run();
}
void Store::exportCsv(const std::filesystem::path& dir){
    auto ms=modes();auto ns=names();
    std::ofstream t(dir/"trades.csv",std::ios::binary|std::ios::trunc);
    t<<"key,id,item_id,item_name,side,price_copper,quantity,created_utc_epoch,fulfilled_utc_epoch,included,override\n";
    for(auto& x:trades()) if(!x.deleted) t<<csv(x.key)<<','<<x.id<<','<<x.item<<','<<csv(ns[x.item])<<','<<(x.side==Buy?"buy":"sell")<<','<<x.price<<','<<x.qty<<','<<x.created<<','<<x.purchased<<','<<included(x.created,x.overrideInclude,ms)<<','<<x.overrideInclude<<"\n";
    std::ofstream o(dir/"orders.csv",std::ios::binary|std::ios::trunc);
    o<<"key,id,item_id,item_name,side,price_copper,last_remaining,max_observed_remaining,matched,inferred_cancel_qty,manual_cancel_qty,status,included,created_utc_epoch,first_seen_utc_epoch,last_seen_utc_epoch\n";
    for(auto& x:orders())o<<csv(x.key)<<','<<x.id<<','<<x.item<<','<<csv(ns[x.item])<<','<<(x.side==Buy?"buy":"sell")<<','<<x.price<<','<<x.remaining<<','<<x.maxRemaining<<','<<x.matched<<','<<x.cancelled<<','<<x.cancelOverride<<','<<csv(x.status)<<','<<included(x.created,x.overrideInclude,ms)<<','<<x.created<<','<<x.firstSeen<<','<<x.lastSeen<<"\n";
    std::ofstream e(dir/"order_events.csv",std::ios::binary|std::ios::trunc);
    e<<"order_key,observed_utc_epoch,remaining,matched,inferred_cancel_qty,status\n";
    Stmt ev(db,"SELECT order_key,observed_at,remaining,matched,cancelled,status FROM order_events ORDER BY seq");
    while(ev.row())e<<csv(ev.str(0))<<','<<ev.num(1)<<','<<ev.num(2)<<','<<ev.num(3)<<','<<ev.num(4)<<','<<csv(ev.str(5))<<"\n";
    std::ofstream m(dir/"matched_trades.csv",std::ios::binary|std::ios::trunc);
    m<<"item_id,item_name,buy_key,sell_key,bought_utc_epoch,sold_utc_epoch,quantity,buy_unit_copper,sell_unit_copper,estimated_fees_copper,profit_copper\n";
    for(auto& x:summarize(trades(),orders(),ms).matches)
        m<<x.item<<','<<csv(ns[x.item])<<','<<csv(x.buyKey)<<','<<csv(x.sellKey)<<','<<x.boughtAt<<','<<x.soldAt<<','<<x.quantity<<','<<x.buyUnit<<','<<x.sellUnit<<','<<x.fees<<','<<x.profit<<"\n";
    t.close();o.close();e.close();m.close();if(!t||!o||!e||!m)throw std::runtime_error("CSV export failed.");
}
}
