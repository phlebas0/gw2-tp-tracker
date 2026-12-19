#include "store.hpp"
#include <iostream>
#include <filesystem>
#include <stdexcept>
using namespace tp;
void require(bool condition,const char* what){if(!condition)throw std::runtime_error(what);}
Trade trade(int id,Side s,Coin price,Coin qty,Time created,Time purchased,int item=1){
    Trade t;t.id=id;t.side=s;t.price=price;t.qty=qty;t.created=created;t.purchased=purchased;t.item=item;t.key=std::to_string(id)+":"+std::to_string(s)+":"+std::to_string(purchased);return t;
}
Order order(int id,Side s,Coin price,Coin qty,Time created,int item=1){
    Order o;o.id=id;o.side=s;o.price=price;o.remaining=qty;o.created=created;o.item=item;o.key=orderKey(o);return o;
}
int main(){
    try{
        std::vector<Mode> modes{{100,true},{200,false},{300,true}};
        require(included(150,-1,modes)&&!included(250,-1,modes)&&included(300,-1,modes),"pause classification");
        require(!included(99,-1,modes)&&included(50,1,modes),"pre-start classification/manual inclusion");
        require(fee(1,5)==1&&fee(101,5)==6&&fee(10000,10)==1000,"integer copper fee rounding");
        auto b=trade(1,Buy,5000,100,110,120);
        auto excluded=trade(2,Buy,1,50,250,260);
        auto s=trade(3,Sell,6500,100,190,290);
        auto summary=summarize({b,excluded,s},{},modes);
        require(summary.realised==52500&&summary.stockQty==0&&summary.excludedTrades==1,"FIFO and pre-pause sell");
        auto canceled=order(4,Sell,7000,100,140);
        std::vector<Order> orders;
        reconcile(orders,{canceled},{},150);
        reconcile(orders,{}, {},460);
        require(orders[0].status=="Pending"&&orders[0].cancelled==0,"no immediate cancellation");
        reconcile(orders,{}, {},760);
        require(orders[0].status=="Likely cancelled"&&orders[0].cancelled==100,"delayed cancellation");
        summary=summarize({b,s,excluded},orders,modes);
        require(summary.cancelFees==35000&&summary.realised==17500,"relisting loss");
        auto late=trade(4,Sell,7000,40,140,410);
        reconcile(orders,{}, {late},1060);
        require(orders[0].cancelled==60,"late fill corrects estimate");
        late.deleted=true;
        reconcile(orders,{}, {late},1360);
        require(orders[0].cancelled==60,"deleted completed fill still reconciles raw order history");
        late.deleted=false;

        orders[0].cancelOverride=0;
        require(summarize({b,s},orders,modes).cancelFees==0,"manual fee override");
        auto smallSell=trade(5,Sell,100,200,320,330);
        summary=summarize({smallSell},{},modes);
        require(summary.realised==0&&summary.unmatched==200,"unmatched sales not free profit");
        auto b1=trade(6,Buy,100,5,320,321);
        auto b2=trade(7,Buy,150,5,320,322);
        auto s2=trade(8,Sell,200,8,323,324);
        summary=summarize({s2,b2,b1},{},modes);
        require(summary.matchedCost==950&&summary.stockCost==300&&summary.realised==410,"FIFO partial allocation");
        require(summary.matches.size()==2&&summary.matches[0].quantity==5&&summary.matches[1].quantity==3,"FIFO match rows");
        require(summary.matches[0].buyKey==b1.key&&summary.matches[1].buyKey==b2.key&&summary.matches[1].sellKey==s2.key,"matched provenance");
        require(summary.matches[0].profit+summary.matches[1].profit==summary.realised&&summary.matches[0].fees+summary.matches[1].fees==summary.saleFees,"matched rows reconcile");
        auto sess=summarize({s2,b2,b1},{},modes,322);
        require(sess.sessionBought==750&&sess.sessionSold==1600&&sess.sessionProfit==410,"session profit uses prior-session cost basis");
        sess=summarize({s2,b2,b1},{},modes,325);
        require(sess.sessionBought==0&&sess.sessionSold==0&&sess.sessionProfit==0&&sess.realised==410,"previous fulfilments excluded from current session");
        b1.deleted=true;
        sess=summarize({s2,b2,b1},{},modes,322);
        require(sess.deletedTrades==1&&sess.unmatched==3&&sess.matches.size()==1&&sess.sessionBought==750,"deletion recalculates FIFO");
        b1.deleted=false;
        auto openB=order(19,Buy,100,2,80),openS=order(20,Sell,400,3,80);
        sess=summarize({}, {openB,openS},modes,322);
        require(sess.openBuyGold==200&&sess.openSellGold==1200,"gross account order value including pre-tracker orders");
        auto missing=order(21,Sell,200,5,320);missing.status="Likely cancelled";missing.cancelled=5;missing.missingSince=325;
        sess=summarize({}, {missing},modes,322);
        require(sess.sessionProfit==-50&&sess.realised==-50,"session cancellation deduction");
        sess=summarize({}, {missing},modes,326);
        require(sess.sessionProfit==0&&sess.realised==-50,"historic cancellation outside session");

        auto tinyA=trade(22,Buy,1,1,320,321),tinyB=trade(23,Buy,1,2,320,322),tinyS=trade(24,Sell,2,3,323,324);
        auto tiny=summarize({tinyA,tinyB,tinyS},{},modes);
        require(tiny.matches.size()==2&&tiny.matches[0].fees+tiny.matches[1].fees==tiny.saleFees&&tiny.saleFees==2,"no duplicate rounding");

        auto a1=order(9,Sell,7000,10,400),a2=order(10,Sell,7000,10,400);
        auto unrelated=trade(11,Sell,7000,5,400,450);
        orders.clear();reconcile(orders,{a1,a2},{},450);reconcile(orders,{}, {unrelated},750);reconcile(orders,{}, {unrelated},1050);
        require(orders[0].status=="Uncertain"&&orders[1].cancelled==0,"ambiguous reconciliation");

        auto p=std::filesystem::temp_directory_path()/"tp_tracker_ledger_test_v02.db";
        auto cleanup=[&](){std::filesystem::remove(p);std::filesystem::remove(p.string()+"-wal");std::filesystem::remove(p.string()+"-shm");std::filesystem::remove(p.string()+".pre-v2.bak");};
        cleanup();
        {
            Store db(p);for(auto m:modes)db.mode(m.at,m.enabled);
            db.ingest({b,s,excluded},{canceled},150);
            db.ingest({b,s,excluded},{},460);
            require(db.trades().size()==3,"idempotent replay");
            db.overrideTrade(excluded.key,1);db.item(1,"Test Item");db.setMeta("account_id","test-account");

            db.mode(500,false);db.exec("DROP TABLE deleted_trades; PRAGMA user_version=1;");

        }
        {
            Store db(p);require(db.trades().size()==3&&db.modes().size()==4,"restart persistence");
            require(db.names().at(1)=="Test Item"&&db.meta("account_id")=="test-account","metadata persistence");
            require(std::filesystem::exists(p.string()+".pre-v2.bak"),"v1 pre-migration backup");
            sqlite3* backup=nullptr;
            require(sqlite3_open_v2((p.string()+".pre-v2.bak").c_str(),&backup,SQLITE_OPEN_READONLY,nullptr)==SQLITE_OK,"backup opens");
            sqlite3_stmt* statement=nullptr;
            require(sqlite3_prepare_v2(backup,"SELECT count(*) FROM trades",-1,&statement,nullptr)==SQLITE_OK&&sqlite3_step(statement)==SQLITE_ROW&&sqlite3_column_int(statement,0)==3,"backup retains original rows");
            sqlite3_finalize(statement);sqlite3_close(backup);

            db.resumeContinuous(600);
            auto classified=db.modes();
            require(!included(550,-1,classified)&&included(601,-1,classified),"historic pause preserved, future always active");
            db.setDeleted(b.key,true,620);
            db.ingest({b,s,excluded},{},700);
            auto saved=db.trades();bool deleted=false;
            for(auto& q:saved)if(q.key==b.key)deleted=q.deleted;
            require(deleted&&saved.size()==3,"repeated API sync cannot resurrect deleted row");
            require(summarize(saved,db.orders(),db.modes()).deletedTrades==1,"deleted excluded from totals");
            db.setDeleted(b.key,false,710);
            for(auto& q:db.trades())require(!q.deleted,"restore works");

            db.ingest({b,s,excluded},{},760);
            auto os=db.orders();require(os.size()==1&&os[0].cancelled==100,"restart reconciliation");
            db.overrideOrder(os[0].key,-1,0);db.ingest({b,s,excluded},{},1060);
            require(db.orders()[0].cancelOverride==0,"manual correction survives poll");
            int overrideCount=0;for(auto t:db.trades())if(t.overrideInclude==1)++overrideCount;
            require(overrideCount==1,"manual scope survives poll");
            auto exportDir=std::filesystem::temp_directory_path()/"tp_tracker_export_test_v02";
            std::filesystem::create_directories(exportDir);
            db.exportCsv(exportDir);
            for(auto filename:{"trades.csv","orders.csv","order_events.csv","matched_trades.csv"})require(std::filesystem::file_size(exportDir/filename)>50,"CSV export");
            std::filesystem::remove_all(exportDir);
            db.setDeleted(s.key,true,1150);
        }
        {
            Store db(p);
            db.ingest({b,s,excluded},{},1200);
            bool deleted=false;for(auto& x:db.trades())if(x.key==s.key)deleted=x.deleted;
            require(deleted,"deletion survives process restart and replay");
        }
        cleanup();
        std::cout<<"All ledger tests passed.\n";return 0;
    }catch(std::exception& e){std::cerr<<"FAIL: "<<e.what()<<"\n";return 1;}
}
