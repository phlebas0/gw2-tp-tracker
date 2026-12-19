#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <limits>
#include <string>
#include <tuple>
#include <vector>

namespace tp {
using Coin = std::int64_t;
using Time = std::int64_t;
enum Side { Buy = 0, Sell = 1 };
struct Trade {
    std::string key;
    std::int64_t id{}, item{};
    Side side{Buy};
    Coin price{}, qty{};
    Time created{}, purchased{};
    int overrideInclude{-1};
    bool deleted{false};
};
struct Order {
    std::string key;
    std::int64_t id{}, item{};
    Side side{Buy};
    Coin price{}, remaining{}, maxRemaining{}, matched{}, cancelled{};
    Time created{}, firstSeen{}, lastSeen{}, missingSince{};
    int missingPolls{}, overrideInclude{-1};
    Coin cancelOverride{-1};
    std::string status{"Open"};
};
struct Mode { Time at{}; bool enabled{}; };
inline std::string orderKey(const Order& o) {
    return std::to_string(o.side)+":"+std::to_string(o.id)+":"+std::to_string(o.created);
}
inline std::string orderKey(const Trade& t) {
    return std::to_string(t.side)+":"+std::to_string(t.id)+":"+std::to_string(t.created);
}
inline bool included(Time created, int overrideValue, const std::vector<Mode>& modes) {
    if (overrideValue != -1) return overrideValue == 1;
    bool result = false;
    for (const auto& m : modes) {
        if (m.at > created) break;
        result = m.enabled;
    }
    return result;
}

inline Coin fee(Coin gross, int percent) {
    if (gross <= 0) return 0;
    return gross / 100 * percent + (gross % 100 * percent + 99) / 100;
}
struct ItemStats {
    std::int64_t id{};
    Coin bought{}, sold{}, matched{}, unmatched{}, stockQty{}, stockCost{}, profit{}, cancelFees{}, costOfSales{};
};
struct MatchedTrade {
    std::int64_t item{};
    std::string buyKey, sellKey;
    Time boughtAt{}, soldAt{};
    Coin quantity{}, buyUnit{}, sellUnit{}, fees{}, profit{};
};
struct Summary {
    Coin spent{}, grossSales{}, matchedCost{}, matchedRevenue{}, saleFees{}, cancelFees{},
         realised{}, stockCost{}, stockQty{}, unmatched{}, openBuyGold{}, openSellQty{}, openSellGold{};
    Coin sessionBought{}, sessionSold{}, sessionProfit{};
    int includedTrades{}, excludedTrades{}, deletedTrades{}, inferredCancels{}, pendingOrders{};
    std::vector<ItemStats> items;
    std::vector<MatchedTrade> matches;
};

inline Coin allocatedFee(Coin totalFees, Coin quantity, Coin matched) {
    if(quantity<=0 || matched<=0) return 0;
    return totalFees/quantity*matched + ((totalFees%quantity)*matched+quantity-1)/quantity;
}
inline Summary summarize(std::vector<Trade> trades, const std::vector<Order>& orders,
                         const std::vector<Mode>& modes, Time sessionStart=std::numeric_limits<Time>::max()) {
    std::stable_sort(trades.begin(), trades.end(), [](const auto& a, const auto& b) {
        return std::tie(a.purchased, a.side, a.id, a.key) < std::tie(b.purchased,b.side,b.id,b.key);
    });
    struct Lot { Coin qty, unit; std::string key; Time at; };
    std::map<std::int64_t, std::deque<Lot>> lots;
    std::map<std::int64_t, ItemStats> items;
    Summary s;
    for (auto& t : trades) {
        if(t.deleted) { ++s.deletedTrades; continue; }
        if (!included(t.created,t.overrideInclude,modes)) { ++s.excludedTrades; continue; }
        ++s.includedTrades;
        auto& item = items[t.item]; item.id=t.item;
        auto& inventory=lots[t.item];
        bool inSession=t.purchased>=sessionStart;
        if (t.side==Buy) {
            inventory.push_back({t.qty,t.price,t.key,t.purchased});
            s.spent+=t.qty*t.price; item.bought+=t.qty;
            if(inSession)s.sessionBought+=t.qty*t.price;
        } else {
            auto q=t.qty; Coin cost=0, matched=0, fillFees=0;
            auto gross=t.qty*t.price;
            auto totalFees=fee(gross,5)+fee(gross,10);
            while (q>0 && !inventory.empty()) {
                auto& lot=inventory.front();
                auto n=std::min(q,lot.qty);
                auto rowFee=allocatedFee(totalFees,t.qty,matched+n)-fillFees;
                auto rowProfit=n*(t.price-lot.unit)-rowFee;
                s.matches.push_back({t.item,lot.key,t.key,lot.at,t.purchased,n,lot.unit,t.price,rowFee,rowProfit});
                matched+=n;fillFees+=rowFee;cost+=n*lot.unit;lot.qty-=n;q-=n;
                if (!lot.qty) inventory.pop_front();
            }
            auto p=matched*t.price-cost-fillFees;
            s.grossSales+=gross; s.matchedRevenue+=matched*t.price; s.matchedCost+=cost;
            s.saleFees+=fillFees; s.realised+=p; s.unmatched+=q;
            if(inSession){s.sessionSold+=gross;s.sessionProfit+=p;}
            item.sold+=t.qty; item.matched+=matched; item.unmatched+=q;
            item.costOfSales+=cost; item.profit+=p;
        }
    }
    for (auto& [id, queue] : lots) {
        auto& item=items[id];
        for(auto& l : queue) { item.stockQty+=l.qty; item.stockCost+=l.qty*l.unit; }
        s.stockQty+=item.stockQty; s.stockCost+=item.stockCost;
    }
    for (auto& o : orders) {

        if(o.status=="Open") {
            if(o.side==Buy) s.openBuyGold+=o.remaining*o.price;
            else {s.openSellQty+=o.remaining;s.openSellGold+=o.remaining*o.price;}
        }
        if (!included(o.created,o.overrideInclude,modes)) continue;
        auto& item=items[o.item]; item.id=o.item;
        if(o.status=="Pending") ++s.pendingOrders;
        if(o.status=="Likely cancelled") ++s.inferredCancels;
        const auto cancelled = o.cancelOverride>=0 ? o.cancelOverride : o.cancelled;
        if(o.side==Sell && o.status!="Open" && cancelled>0) {
            auto loss=fee(cancelled*o.price,5);
            s.cancelFees+=loss; s.realised-=loss; item.cancelFees+=loss; item.profit-=loss;

            if(o.missingSince>0&&o.missingSince>=sessionStart)s.sessionProfit-=loss;
        }
    }
    for(auto& [id,i]:items) s.items.push_back(i);
    std::sort(s.items.begin(),s.items.end(),[](auto& a, auto& b){return a.profit>b.profit;});
    return s;
}

inline void reconcile(std::vector<Order>& orders, const std::vector<Order>& current,
                      const std::vector<Trade>& history, Time now) {
    std::map<std::string,std::size_t> index;
    for(std::size_t i=0;i<orders.size();++i) index[orders[i].key]=i;
    std::map<std::string,bool> present;
    for(auto incoming:current) {
        present[incoming.key]=true;
        auto it=index.find(incoming.key);
        if(it==index.end()){
            incoming.maxRemaining=incoming.remaining; incoming.firstSeen=now; incoming.lastSeen=now;
            index[incoming.key]=orders.size(); orders.push_back(incoming);
        } else {
            auto& o=orders[it->second];
            o.remaining=incoming.remaining; o.maxRemaining=std::max(o.maxRemaining,o.remaining);
            o.lastSeen=now; o.missingSince=0; o.missingPolls=0; o.cancelled=0; o.status="Open";
        }
    }
    using MatchKey=std::tuple<int,std::int64_t,Coin,Time>;
    std::map<MatchKey,std::vector<std::size_t>> bySignature;
    std::vector<bool> ambiguous(orders.size(),false);
    for(std::size_t i=0;i<orders.size();++i) {
        auto& o=orders[i]; o.matched=0;
        bySignature[{o.side,o.item,o.price,o.created}].push_back(i);
    }
    for(auto& t:history) {
        auto exact=index.find(orderKey(t));
        if(exact!=index.end() && orders[exact->second].item==t.item &&
           orders[exact->second].price==t.price) { orders[exact->second].matched+=t.qty; continue; }
        auto it=bySignature.find({t.side,t.item,t.price,t.created});
        if(it==bySignature.end()) continue;
        if(it->second.size()==1) orders[it->second.front()].matched+=t.qty;
        else for(auto i:it->second) ambiguous[i]=true;
    }
    for(std::size_t i=0;i<orders.size();++i) {
        auto& o=orders[i];
        if(present.count(o.key)) continue;
        if(o.missingSince==0) { o.missingSince=now; o.missingPolls=1; }
        else ++o.missingPolls;
        o.cancelled=0;
        if(o.missingPolls<2 || now-o.missingSince<300) {o.status="Pending";continue;}
        if(ambiguous[i]) {o.status="Uncertain";continue;}

        auto missing=std::min(o.remaining,std::max<Coin>(0,o.maxRemaining-o.matched));
        if(missing>0) {o.cancelled=missing;o.status="Likely cancelled";}
        else o.status="Closed / filled";
    }
}
}
