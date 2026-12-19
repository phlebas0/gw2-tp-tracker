#include <Nexus.h>
#include <imgui.h>
#include "api.hpp"
#include "store.hpp"
#include <atomic>
#include <condition_variable>
#include <thread>
#include <mutex>
#include <memory>
#include <deque>
#include <set>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <stdexcept>

namespace {
using namespace tp;
AddonAPI_t* nexus=nullptr;
AddonDefinition_t definition{};
std::filesystem::path directory;
std::atomic<bool> stopping{false};

std::thread worker;
std::mutex mutex;
std::condition_variable wake;
struct View {
    Summary stats;
    std::vector<Trade> trades;
    std::vector<Order> orders;
    std::vector<Mode> modes;
    std::map<std::int64_t,std::string> names;
    std::string status{"Initialising"}, notice, account;
    Time lastSync{}, sessionStart{};
    std::chrono::steady_clock::time_point nextRefresh{}, manualRefreshAfter{};
    bool connected{}, busy{}, hasKey{};
};
std::shared_ptr<const View> view=std::make_shared<View>();
enum class Action { Key, Forget, Sync, Trade, DeleteTrade, Order, Export, ResetSession };
struct Command {Action action;std::string text;Time at{};int value{};Coin quantity{-1};};
std::deque<Command> queue;
void send(Command command){
    {std::lock_guard<std::mutex> guard(mutex);queue.push_back(std::move(command));}
    wake.notify_one();
}
std::shared_ptr<const View> currentView(){std::lock_guard<std::mutex> g(mutex);return view;}
void publish(View v){auto ptr=std::make_shared<View>(std::move(v));std::lock_guard<std::mutex> g(mutex);view=std::move(ptr);}
void workerMain(){
    View v;v.sessionStart=now();
    std::string key;
    try{
        struct InstanceLock {
            HANDLE h{};
            InstanceLock() {
                h=CreateMutexW(nullptr,FALSE,L"Local\\GW2TPTracker");
                const DWORD error=GetLastError();
                if(!h||error==ERROR_ALREADY_EXISTS){if(h)CloseHandle(h);h=nullptr;throw std::runtime_error("TP Tracker is already open in another client.");}
            }
            ~InstanceLock(){if(h)CloseHandle(h);}
        } lock;
        std::filesystem::create_directories(directory);
        Store db(directory/"trades.db");
        db.resumeContinuous(now());
        auto reload=[&]{
            v.trades=db.trades();v.orders=db.orders();v.modes=db.modes();v.names=db.names();
            v.stats=summarize(v.trades,v.orders,v.modes,v.sessionStart);
            v.account=db.meta("account_id");
            auto s=db.meta("last_sync");v.lastSync=s.empty()?0:std::stoll(s);
            std::reverse(v.trades.begin(),v.trades.end());
        };
        reload();
        bool needsSync=false;
        auto next=std::chrono::steady_clock::now();
        auto lastAttempt=next-std::chrono::minutes(10);
        auto connect=[&](const std::string& candidate,Time start,bool persist){
            Api api(candidate,stopping);
            auto account=api.account();
            auto old=db.meta("account_id");
            if(!old.empty()&&old!=account)throw std::runtime_error("Database belongs to another account. Back it up before switching.");
            if(old.empty())db.setMeta("account_id",account);
            if(db.modes().empty())db.mode(start,true);
            if(persist)saveKey(directory/"api-key.bin",candidate);
            key=candidate;v.connected=true;v.hasKey=true;v.status="Connected";
            needsSync=true;next=std::chrono::steady_clock::now();v.nextRefresh=next;
            reload();
        };
        try{
            auto stored=readKey(directory/"api-key.bin");
            if(!stored.empty())connect(stored,now(),false);
            else v.status="Enter an API key in Settings";
        }catch(const std::exception& e){v.status=e.what();v.connected=false;}
        publish(v);
        while(!stopping.load()){
            std::deque<Command> pending;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if(queue.empty()&&!stopping.load()) {
                    if(key.empty())wake.wait(lock,[]{return stopping.load()||!queue.empty();});
                    else if(!needsSync)wake.wait_until(lock,next,[]{return stopping.load()||!queue.empty();});
                }
                if(!stopping.load())pending.swap(queue);
            }
            for(auto& c:pending){
                try{
                    switch(c.action){
                    case Action::Key:
                        if(c.text.empty())throw std::runtime_error("Enter an API key.");
                        v.busy=true;v.status="Checking key...";publish(v);
                        connect(c.text,c.at,true);v.notice="API key saved.";
                        break;
                    case Action::Forget:
                        saveKey(directory/"api-key.bin","");key.clear();v.connected=false;v.hasKey=false;needsSync=false;
                        v.status="Key removed.";break;
                    case Action::Sync:
                        if(!key.empty()&&std::chrono::steady_clock::now()-lastAttempt>=std::chrono::seconds(60))needsSync=true;
                        break;
                    case Action::Trade: db.overrideTrade(c.text,c.value);v.notice="Transaction updated.";break;
                    case Action::DeleteTrade: db.setDeleted(c.text,c.value!=0,c.at);v.notice=c.value?"Transaction deleted.":"Transaction restored.";break;
                    case Action::ResetSession: v.sessionStart=c.at;v.notice.clear();break;
                    case Action::Order: db.overrideOrder(c.text,c.value,c.quantity);v.notice="Order updated.";break;
                    case Action::Export: db.exportCsv(directory);v.notice="CSV files exported.";break;
                    }
                    reload();
                }catch(const std::exception& e){v.notice=e.what();}
                v.busy=false;publish(v);

            }
            if(stopping.load())break;
            if(!key.empty()&&(needsSync||std::chrono::steady_clock::now()>=next)){
                needsSync=false;lastAttempt=std::chrono::steady_clock::now();v.manualRefreshAfter=lastAttempt+std::chrono::seconds(60);
                v.busy=true;v.status="Synchronising...";publish(v);
                try{
                    Api api(key,stopping);
                    auto poll=api.poll();
                    if(stopping.load())break;
                    db.ingest(poll.history,poll.current,now());
                    reload();

                    try{
                        std::set<std::int64_t> missing;
                        for(auto& t:v.trades)if(!v.names.count(t.item))missing.insert(t.item);
                        for(auto& o:v.orders)if(!v.names.count(o.item))missing.insert(o.item);
                        std::vector<std::int64_t> ids;
                        for(auto id:missing){ids.push_back(id);if(ids.size()==200)break;}
                        for(auto& [id,name]:api.items(ids))db.item(id,name);
                        v.names=db.names();
                    }catch(...){v.notice="Trades saved. Some item names are missing.";}
                    v.status="Connected";v.connected=true;
                }catch(const std::exception& e){v.status=e.what();v.connected=false;}
                next=std::chrono::steady_clock::now()+std::chrono::minutes(5);v.nextRefresh=next;
                v.busy=false;publish(v);
            }
        }

        std::deque<Command> final;
        {std::lock_guard<std::mutex> guard(mutex);final.swap(queue);}
        for(auto& c:final){
            if(c.action==Action::DeleteTrade)db.setDeleted(c.text,c.value!=0,c.at);
            if(c.action==Action::Trade)db.overrideTrade(c.text,c.value);
            if(c.action==Action::Order)db.overrideOrder(c.text,c.value,c.quantity);
        }
    }catch(const std::exception& e){v.busy=false;v.connected=false;v.status=e.what();publish(v);}
}
std::atomic<bool> showWindow{true};
bool showDetails=false;
void toggleWindow(const char*,bool release){if(!release)showWindow.store(!showWindow.load());}
char keyBuffer[257]{};
char searchBuffer[128]{};
bool showExcluded=false,showDeleted=false;
int transactionPage=0, matchedPage=0;
std::string deleteKey,deleteLabel;
bool deleteRequested=false;
std::string selectedOrder;
int manualQty=0;
std::string name(const View& v,std::int64_t id){auto i=v.names.find(id);return i==v.names.end()?"Item #"+std::to_string(id):i->second;}
std::string lower(std::string s){for(char& c:s)if(c>='A'&&c<='Z')c=char(c-'A'+'a');return s;}
bool matches(const View& v,std::int64_t item){return lower(name(v,item)).find(lower(searchBuffer))!=std::string::npos;}
int cycle(int val){return val== -1?0:val==0?1:-1;}
const char* overrideText(int val){return val== -1?"Auto":val==0?"Exclude":"Include";}
const ImVec4 green(0.49f,0.86f,0.59f,1.f),red(1.f,0.43f,0.38f,1.f),amber(0.94f,0.77f,0.39f,1.f);
void valueLine(const char* label,Coin amount,bool profit=false){
    ImGui::TextDisabled("%s",label);ImGui::SameLine(190);
    auto n=money(amount);
    if(profit)ImGui::TextColored(amount>=0?green:red,"%s",n.c_str());
    else ImGui::Text("%s",n.c_str());
}
void licences(){
    if(ImGui::Button("Licences"))ImGui::OpenPopup("Licences");
    if(ImGui::BeginPopupModal("Licences",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
        HMODULE module{};
        if(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(&definition),&module)){
            auto resource=FindResourceW(module,MAKEINTRESOURCEW(63),MAKEINTRESOURCEW(10));
            auto loaded=resource?LoadResource(module,resource):nullptr;
            auto data=loaded?static_cast<const char*>(LockResource(loaded)):nullptr;
            if(data){
                ImGui::BeginChild("notices",ImVec2(600,380),true,ImGuiWindowFlags_HorizontalScrollbar);
                ImGui::TextUnformatted(data,data+SizeofResource(module,resource));
                ImGui::EndChild();
            }
        }
        if(ImGui::Button("Close"))ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}
void settings(const View& v){
    ImGui::TextWrapped("API key permissions: account, tradingpost.");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##apikey",keyBuffer,sizeof(keyBuffer),ImGuiInputTextFlags_Password);
    if(ImGui::Button("Save & connect")){
        send({Action::Key,keyBuffer,now()});SecureZeroMemory(keyBuffer,sizeof(keyBuffer));
    }
    ImGui::SameLine();
    if(ImGui::Button("Forget key")){send({Action::Forget,{}});SecureZeroMemory(keyBuffer,sizeof(keyBuffer));}
    ImGui::Separator();
    ImGui::TextUnformatted("Database");
    ImGui::TextWrapped("%s",(directory/"trades.db").u8string().c_str());
    if(ImGui::Button("Export CSV"))send({Action::Export,{}});
    ImGui::TextWrapped("Shortcut: Alt+Shift+T (change in Nexus). Refreshes every 5 minutes.");
    ImGui::TextWrapped("Include or delete trades in Transactions.");
    ImGui::TextWrapped("Sessions start when the addon loads.");
    if(ImGui::Button("Reset session stats"))send({Action::ResetSession,{},now()});
    ImGui::TextWrapped("Fees are estimates. Sales without a tracked purchase do not count towards profit.");
    licences();
}
void pageControls(const char* label,int& page,std::size_t count){
    constexpr int perPage=100;
    const int pages=std::max(1,int((count+perPage-1)/perPage));
    page=std::clamp(page,0,pages-1);
    ImGui::PushID(label);
    if(page>0&&ImGui::SmallButton("Previous"))--page;
    if(page>0)ImGui::SameLine();
    ImGui::TextDisabled("Page %d / %d | %zu rows",page+1,pages,count);
    if(page+1<pages){ImGui::SameLine();if(ImGui::SmallButton("Next"))++page;}
    ImGui::PopID();
}
void ledger(const View& v){
    if(ImGui::Checkbox("Show excluded",&showExcluded))transactionPage=0;
    ImGui::SameLine();
    if(ImGui::Checkbox("Show deleted",&showDeleted))transactionPage=0;
    std::vector<const Trade*> visible;
    for(auto& t:v.trades){
        bool active=included(t.created,t.overrideInclude,v.modes);
        if(t.deleted){if(!showDeleted)continue;}
        else if(!showExcluded&&!active)continue;
        if(matches(v,t.item))visible.push_back(&t);
    }
    pageControls("transactions",transactionPage,visible.size());
    if(ImGui::BeginTable("ledger",7,ImGuiTableFlags_RowBg|ImGuiTableFlags_BordersInnerH|ImGuiTableFlags_Resizable|ImGuiTableFlags_ScrollY,ImVec2(0,320))){
        ImGui::TableSetupColumn("Item",ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Side",ImGuiTableColumnFlags_WidthFixed,38);
        ImGui::TableSetupColumn("Qty",ImGuiTableColumnFlags_WidthFixed,45);
        ImGui::TableSetupColumn("Unit price",ImGuiTableColumnFlags_WidthFixed,116);
        ImGui::TableSetupColumn("Total",ImGuiTableColumnFlags_WidthFixed,125);
        ImGui::TableSetupColumn("Fulfilled UTC",ImGuiTableColumnFlags_WidthFixed,160);
        ImGui::TableSetupColumn("Action",ImGuiTableColumnFlags_WidthFixed,145);
        ImGui::TableSetupScrollFreeze(0,1);ImGui::TableHeadersRow();
        for(std::size_t i=transactionPage*100;i<std::min(visible.size(),std::size_t((transactionPage+1)*100));++i){
            auto& t=*visible[i];bool active=included(t.created,t.overrideInclude,v.modes);
            ImGui::PushID(t.key.c_str());ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);ImGui::TextUnformatted(name(v,t.item).c_str());
            ImGui::TableSetColumnIndex(1);ImGui::TextUnformatted(t.side==Buy?"Buy":"Sell");
            ImGui::TableSetColumnIndex(2);ImGui::Text("%lld",static_cast<long long>(t.qty));
            ImGui::TableSetColumnIndex(3);ImGui::TextUnformatted(money(t.price).c_str());
            ImGui::TableSetColumnIndex(4);ImGui::TextUnformatted(money(t.price*t.qty).c_str());
            ImGui::TableSetColumnIndex(5);ImGui::TextUnformatted(utc(t.purchased).c_str());
            ImGui::TableSetColumnIndex(6);
            if(t.deleted){
                ImGui::TextDisabled("Deleted");ImGui::SameLine();
                if(ImGui::SmallButton("Restore"))send({Action::DeleteTrade,t.key,now(),0});
            }else{
                if(!active){
                    if(ImGui::SmallButton("Include"))send({Action::Trade,t.key,0,1});
                    ImGui::SameLine();
                }
                if(ImGui::SmallButton("Delete")){
                    deleteKey=t.key;
                    deleteLabel=std::string(t.side==Buy?"Buy ":"Sell ")+std::to_string(t.qty)+" x "+name(v,t.item)+" ("+money(t.qty*t.price)+")";
                    deleteRequested=true;
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if(deleteRequested){ImGui::OpenPopup("Delete transaction?");deleteRequested=false;}
    if(ImGui::BeginPopupModal("Delete transaction?",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
        ImGui::TextUnformatted(deleteLabel.c_str());
        ImGui::TextWrapped("Are you sure? This trade will no longer count towards your stats. You can restore it later.");
        if(ImGui::Button("Cancel"))ImGui::CloseCurrentPopup();
        ImGui::SameLine();
        if(ImGui::Button("Delete transaction")){
            send({Action::DeleteTrade,deleteKey,now(),1});
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if(visible.empty())ImGui::TextDisabled("No matching transactions.");
}
void matchedTrades(const View& v){
    std::vector<const MatchedTrade*> visible;
    for(auto it=v.stats.matches.rbegin();it!=v.stats.matches.rend();++it)if(matches(v,it->item))visible.push_back(&*it);
    pageControls("matched",matchedPage,visible.size());
    if(ImGui::BeginTable("matched_trades",8,ImGuiTableFlags_RowBg|ImGuiTableFlags_BordersInnerH|ImGuiTableFlags_Resizable|ImGuiTableFlags_ScrollY|ImGuiTableFlags_ScrollX,ImVec2(0,320))){
        ImGui::TableSetupColumn("Item",ImGuiTableColumnFlags_WidthFixed,160);
        ImGui::TableSetupColumn("Qty",ImGuiTableColumnFlags_WidthFixed,40);
        ImGui::TableSetupColumn("Buy / unit",ImGuiTableColumnFlags_WidthFixed,106);
        ImGui::TableSetupColumn("Sell / unit",ImGuiTableColumnFlags_WidthFixed,106);
        ImGui::TableSetupColumn("Est. fees",ImGuiTableColumnFlags_WidthFixed,100);
        ImGui::TableSetupColumn("Profit",ImGuiTableColumnFlags_WidthFixed,116);
        ImGui::TableSetupColumn("Bought UTC",ImGuiTableColumnFlags_WidthFixed,147);
        ImGui::TableSetupColumn("Sold UTC",ImGuiTableColumnFlags_WidthFixed,147);
        ImGui::TableSetupScrollFreeze(1,1);ImGui::TableHeadersRow();
        for(std::size_t j=matchedPage*100;j<std::min(visible.size(),std::size_t((matchedPage+1)*100));++j){
            auto& t=*visible[j];ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);ImGui::TextUnformatted(name(v,t.item).c_str());
            ImGui::TableSetColumnIndex(1);ImGui::Text("%lld",(long long)t.quantity);
            ImGui::TableSetColumnIndex(2);ImGui::TextUnformatted(money(t.buyUnit).c_str());
            ImGui::TableSetColumnIndex(3);ImGui::TextUnformatted(money(t.sellUnit).c_str());
            ImGui::TableSetColumnIndex(4);ImGui::TextUnformatted(money(t.fees).c_str());
            ImGui::TableSetColumnIndex(5);ImGui::TextColored(t.profit>=0?green:red,"%s",money(t.profit).c_str());
            ImGui::TableSetColumnIndex(6);ImGui::TextUnformatted(utc(t.boughtAt).c_str());
            ImGui::TableSetColumnIndex(7);ImGui::TextUnformatted(utc(t.soldAt).c_str());
        }
        ImGui::EndTable();
    }
    if(visible.empty())ImGui::TextDisabled("No matched trades yet.");
    ImGui::TextDisabled("Oldest purchases matched first. Cancellation fees count towards total profit.");
}
void orderList(const View& v){
    ImGui::TextWrapped("Missing orders are checked twice before estimating cancellations. Select an order to adjust its estimated fees. Open-order totals include all orders.");
    if(ImGui::BeginTable("orders",5,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_ScrollY,ImVec2(0,250))){
        ImGui::TableSetupColumn("Item",ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Side");
        ImGui::TableSetupColumn("Last qty");
        ImGui::TableSetupColumn("Status");
        ImGui::TableSetupColumn("Fee qty");
        ImGui::TableSetupScrollFreeze(0,1);ImGui::TableHeadersRow();int n=0;
        for(auto& o:v.orders){
            if(!matches(v,o.item))continue;if(++n>500)break;
            ImGui::PushID(o.key.c_str());ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if(ImGui::Selectable(name(v,o.item).c_str(),selectedOrder==o.key)){selectedOrder=o.key;manualQty=int(o.cancelOverride>=0?o.cancelOverride:o.cancelled);}
            ImGui::TableSetColumnIndex(1);ImGui::TextUnformatted(o.side==Buy?"Buy":"Sell");
            ImGui::TableSetColumnIndex(2);ImGui::Text("%lld",static_cast<long long>(o.remaining));
            ImGui::TableSetColumnIndex(3);ImGui::TextUnformatted(o.status.c_str());
            ImGui::TableSetColumnIndex(4);ImGui::Text("%lld",static_cast<long long>(o.cancelOverride>=0?o.cancelOverride:o.cancelled));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    for(auto& o:v.orders)if(o.key==selectedOrder){
        ImGui::Separator();
        ImGui::Text("%s | %s",name(v,o.item).c_str(),money(o.price).c_str());
        ImGui::Text("Matched quantity: %lld | Estimated cancelled: %lld",static_cast<long long>(o.matched),static_cast<long long>(o.cancelled));
        ImGui::Text("Status: %s",included(o.created,o.overrideInclude,v.modes)?"Included":"Excluded");
        ImGui::SameLine();
        if(ImGui::SmallButton(overrideText(o.overrideInclude)))send({Action::Order,o.key,0,cycle(o.overrideInclude),o.cancelOverride});
        if(o.side==Sell && o.status!="Open"){
            ImGui::SetNextItemWidth(130);
            ImGui::InputInt("Cancelled quantity",&manualQty);
            if(ImGui::Button("Save quantity"))send({Action::Order,o.key,0,o.overrideInclude,std::clamp<Coin>(manualQty,0,o.maxRemaining)});
            ImGui::SameLine();
            if(ImGui::Button("Use estimate"))send({Action::Order,o.key,0,o.overrideInclude,-1});
        }
        break;
    }
    ImGui::TextDisabled("Showing up to 500 orders.");
}
void itemTable(const View& v){
    if(ImGui::BeginTable("items",4,ImGuiTableFlags_RowBg|ImGuiTableFlags_Resizable|ImGuiTableFlags_ScrollY,ImVec2(0,280))){
        ImGui::TableSetupColumn("Item",ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Sold / matched");
        ImGui::TableSetupColumn("Stock cost");
        ImGui::TableSetupColumn("Net profit");
        ImGui::TableHeadersRow();
        for(auto& i:v.stats.items){
            if(!matches(v,i.id))continue;
            ImGui::TableNextRow();ImGui::TableSetColumnIndex(0);ImGui::TextUnformatted(name(v,i.id).c_str());
            ImGui::TableSetColumnIndex(1);ImGui::Text("%lld / %lld",(long long)i.sold,(long long)i.matched);
            ImGui::TableSetColumnIndex(2);ImGui::TextUnformatted(money(i.stockCost).c_str());
            ImGui::TableSetColumnIndex(3);ImGui::TextColored(i.profit>=0?green:red,"%s",money(i.profit).c_str());
        }
        ImGui::EndTable();
    }
}
void render(){
    try {
        if(!showWindow.load())return;
        auto v=currentView();
        float detailWidth=std::clamp(ImGui::GetIO().DisplaySize.x-36.f,365.f,1070.f);
        ImGui::SetNextWindowSize(ImVec2(showDetails||v->account.empty()?detailWidth:365.f,0),ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.94f);
        if(ImGui::Begin("TP Tracker##tp_tracker",nullptr,ImGuiWindowFlags_AlwaysAutoResize)){
            ImGui::TextColored(v->connected?green:amber,"%s",v->busy?"Synchronising":v->connected?"Tracking":"Offline");
            ImGui::SameLine();
            if(ImGui::SmallButton(showDetails?"Compact":"Details"))showDetails=!showDetails;
            if(v->hasKey&&!v->busy&&std::chrono::steady_clock::now()>=v->manualRefreshAfter){
                ImGui::SameLine();
                if(ImGui::SmallButton("Refresh now"))send({Action::Sync,{}});
            }
            ImGui::Separator();
            ImGui::TextDisabled("All-time net profit (estimate)");
            ImGui::SetWindowFontScale(1.35f);
            ImGui::TextColored(v->stats.realised>=0?green:red,"%s",money(v->stats.realised).c_str());
            ImGui::SetWindowFontScale(1.f);
            ImGui::Separator();
            ImGui::TextDisabled("THIS SESSION");
            valueLine("Value bought",v->stats.sessionBought);
            valueLine("Value sold (gross)",v->stats.sessionSold);
            valueLine("Session net profit",v->stats.sessionProfit,true);
            ImGui::Separator();
            ImGui::TextDisabled("OPEN ORDERS");
            valueLine("Gold in buys",v->stats.openBuyGold);
            valueLine("Gold in sells (gross)",v->stats.openSellGold);
            ImGui::Separator();
            if(v->stats.unmatched)ImGui::TextColored(amber,"Unmatched units sold: %lld",(long long)v->stats.unmatched);
            if(v->hasKey&&!v->busy){
                auto remaining=std::chrono::duration_cast<std::chrono::seconds>(v->nextRefresh-std::chrono::steady_clock::now()).count();
                auto display=std::max<long long>(0,((remaining+14)/15)*15);
                ImGui::TextDisabled("%lld seconds until refresh",display);
            }else if(v->busy)ImGui::TextDisabled("Refreshing...");
            ImGui::TextDisabled("Last sync: %s",utc(v->lastSync).c_str());
            if(!v->connected&&!v->busy){
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+340);
                ImGui::TextColored(amber,"%s",v->status.c_str());
                ImGui::PopTextWrapPos();
            }
            if(!v->account.size()||showDetails){
                ImGui::Separator();
                if(ImGui::BeginTabBar("details")){
                    if(ImGui::BeginTabItem("Transactions")){ImGui::SetNextItemWidth(240);if(ImGui::InputText("Search",searchBuffer,sizeof(searchBuffer)))transactionPage=0;ledger(*v);ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Matched trades")){ImGui::SetNextItemWidth(240);if(ImGui::InputText("Search",searchBuffer,sizeof(searchBuffer)))matchedPage=0;matchedTrades(*v);ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Orders")){ImGui::SetNextItemWidth(240);ImGui::InputText("Search",searchBuffer,sizeof(searchBuffer));orderList(*v);ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Items")){valueLine("Tracked purchases",v->stats.spent);valueLine("Gross sales",v->stats.grossSales);valueLine("Matched purchase cost",v->stats.matchedCost);valueLine("Est. sale fees",v->stats.saleFees);valueLine("Est. cancellation losses",v->stats.cancelFees);valueLine("Stock at cost",v->stats.stockCost);ImGui::Text("Tracked fills: %d | Pending orders: %d",v->stats.includedTrades,v->stats.pendingOrders);ImGui::SetNextItemWidth(260);ImGui::InputText("Search",searchBuffer,sizeof(searchBuffer));itemTable(*v);ImGui::EndTabItem();}
                    if(ImGui::BeginTabItem("Settings",nullptr,v->account.empty()?ImGuiTabItemFlags_SetSelected:0)){settings(*v);ImGui::EndTabItem();}
                    ImGui::EndTabBar();
                }
            }
            if(!v->notice.empty()){ImGui::PushTextWrapPos(ImGui::GetCursorPosX()+340);ImGui::TextDisabled("%s",v->notice.c_str());ImGui::PopTextWrapPos();}
        }
        ImGui::End();
    }catch(...){   }
}
void options(){try{auto v=currentView();settings(*v);}catch(...){}}
void load(AddonAPI_t* api){
    nexus=api;
    try {
        ImGui::SetCurrentContext(static_cast<ImGuiContext*>(api->ImguiContext));
        ImGui::SetAllocatorFunctions(reinterpret_cast<void*(*)(size_t,void*)>(api->ImguiMalloc),reinterpret_cast<void(*)(void*,void*)>(api->ImguiFree));
        auto path=api->Paths_GetAddonDirectory("TPTracker");
        if(!path||!*path)throw std::runtime_error("Nexus data folder unavailable.");
        directory=std::filesystem::path(path);
        stopping=false;worker=std::thread(workerMain);
        api->InputBinds_RegisterWithString("KB_TPTRACKER_TOGGLE",toggleWindow,"ALT+SHIFT+T");
        api->GUI_Register(RT_Render,render);api->GUI_Register(RT_OptionsRender,options);
    }catch(...){stopping=true;wake.notify_all();if(worker.joinable())worker.join();}
}
void unload(){
    if(nexus){nexus->GUI_Deregister(render);nexus->GUI_Deregister(options);nexus->InputBinds_Deregister("KB_TPTRACKER_TOGGLE");}
    stopping=true;wake.notify_all();if(worker.joinable())worker.join();
    {std::lock_guard<std::mutex> guard(mutex);queue.clear();view=std::make_shared<View>();}
    SecureZeroMemory(keyBuffer,sizeof(keyBuffer));nexus=nullptr;
}
}
extern "C" __declspec(dllexport) AddonDefinition_t* GetAddonDef(){
    definition.Signature=static_cast<std::uint32_t>(-194236075);
    definition.APIVersion=NEXUS_API_VERSION;
    definition.Name="TP Tracker";
    definition.Version.Major=0;definition.Version.Minor=2;definition.Version.Build=1;definition.Version.Revision=0;
    definition.Author="TP Tracker contributors";
    definition.Description="Trading Post profit tracker";
    definition.Load=load;definition.Unload=unload;
    return &definition;
}
