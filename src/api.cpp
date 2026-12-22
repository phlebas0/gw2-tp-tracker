#include "api.hpp"
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <ctime>
#include <iterator>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <cctype>
namespace tp {
using json=nlohmann::json;
namespace {
struct Handle {
    HINTERNET h{};
    explicit Handle(HINTERNET value):h(value){if(!h)throw std::runtime_error("Could not start HTTP connection.");}
    ~Handle(){WinHttpCloseHandle(h);}
    operator HINTERNET() const {return h;}
    Handle(const Handle&)=delete;
};
struct Response { json data; int pages{-1}; };
void check(BOOL b){if(!b)throw std::runtime_error("API connection failed ("+std::to_string(GetLastError())+").");}
void stopCheck(const std::atomic<bool>& stop){if(stop.load())throw std::runtime_error("Stopping.");}
Response request(const std::string& path,const std::string& key,const std::atomic<bool>& stop){
    stopCheck(stop);
    if(path.empty()||path[0]!='/')throw std::runtime_error("Invalid API path.");
    if(!key.empty() && (key.size()>256 || !std::all_of(key.begin(),key.end(),[](unsigned char c){return std::isalnum(c)||c=='-';})))
        throw std::runtime_error("Invalid API key format.");
    Handle session(WinHttpOpen(L"TPTracker/0.1.0",WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0));
    check(WinHttpSetTimeouts(session,4000,4000,4000,5000));
    Handle connection(WinHttpConnect(session,L"api.guildwars2.com",INTERNET_DEFAULT_HTTPS_PORT,0));
    std::wstring wpath(path.begin(),path.end());
    Handle req(WinHttpOpenRequest(connection,L"GET",wpath.c_str(),nullptr,WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,WINHTTP_FLAG_SECURE));
    DWORD redirect=WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    check(WinHttpSetOption(req,WINHTTP_OPTION_REDIRECT_POLICY,&redirect,sizeof(redirect)));
    if(!key.empty()){
        std::wstring hdr=L"Authorization: Bearer ";hdr.append(key.begin(),key.end());
        check(WinHttpAddRequestHeaders(req,hdr.c_str(),static_cast<DWORD>(hdr.size()),WINHTTP_ADDREQ_FLAG_ADD));
    }
    check(WinHttpSendRequest(req,WINHTTP_NO_ADDITIONAL_HEADERS,0,WINHTTP_NO_REQUEST_DATA,0,0,0));
    check(WinHttpReceiveResponse(req,nullptr));
    DWORD status=0, size=sizeof(status);
    check(WinHttpQueryHeaders(req,WINHTTP_QUERY_STATUS_CODE|WINHTTP_QUERY_FLAG_NUMBER,WINHTTP_HEADER_NAME_BY_INDEX,&status,&size,WINHTTP_NO_HEADER_INDEX));
    if(status!=200 && status!=206)throw std::runtime_error("API error "+std::to_string(status)+". Check API status and key permissions.");
    wchar_t pages[32]={};size=sizeof(pages);
    int count=-1;
    if(WinHttpQueryHeaders(req,WINHTTP_QUERY_CUSTOM,L"X-Page-Total",pages,&size,WINHTTP_NO_HEADER_INDEX)){
        try{count=std::stoi(pages);}catch(...){throw std::runtime_error("Invalid API page count.");}
    }
    std::string body;
    char buffer[16384];
    while(true){
        stopCheck(stop);
        DWORD read=0;check(WinHttpReadData(req,buffer,sizeof(buffer),&read));
        if(!read)break;
        body.append(buffer,read);
        if(body.size()>20*1024*1024)throw std::runtime_error("API response too large.");
    }
    return {json::parse(body),count};
}
Time parseTime(const std::string& value){

    int y,m,d,h,mi,s;
    if(value.size()<19||std::sscanf(value.c_str(),"%d-%d-%dT%d:%d:%d",&y,&m,&d,&h,&mi,&s)!=6)
        throw std::runtime_error("Invalid API timestamp.");
    SYSTEMTIME st{};st.wYear=WORD(y);st.wMonth=WORD(m);st.wDay=WORD(d);st.wHour=WORD(h);st.wMinute=WORD(mi);st.wSecond=WORD(s);
    FILETIME ft{};check(SystemTimeToFileTime(&st,&ft));
    ULARGE_INTEGER x{};x.LowPart=ft.dwLowDateTime;x.HighPart=ft.dwHighDateTime;
    Time t=static_cast<Time>(x.QuadPart/10000000ULL)-11644473600LL;
    std::size_t p=19;
    if(p<value.size()&&value[p]=='.'){++p;while(p<value.size()&&std::isdigit(static_cast<unsigned char>(value[p])))++p;}
    if(p==value.size()||value[p]=='Z')return t;
    int oh=0,om=0;
    if((value[p]!='+'&&value[p]!='-')||std::sscanf(value.c_str()+p+1,"%d:%d",&oh,&om)!=2||oh>23||om>59)
        throw std::runtime_error("Unsupported API timestamp offset.");
    return t-(value[p]=='+'?1:-1)*(oh*3600+om*60);
}
std::vector<json> paginate(const std::string& endpoint,const std::string& key,const std::atomic<bool>& stop){
    std::vector<json> out;
    constexpr int limit=200;
    int total=-1;
    for(int i=0;i<500;++i){
        auto res=request(endpoint+"?page="+std::to_string(i)+"&page_size="+std::to_string(limit),key,stop);
        if(!res.data.is_array())throw std::runtime_error("Invalid transaction response.");
        if(i==0)total=res.pages;
        else if(total>=0&&res.pages>=0&&total!=res.pages)throw std::runtime_error("Transactions changed during refresh. Will retry.");
        for(auto& j:res.data)out.push_back(j);
        if(total>=0){
            if(i+1>=total)return out;
            if(res.data.size()!=limit)throw std::runtime_error("Incomplete API response. No changes saved.");
        }else if(res.data.size()<limit)return out;
    }
    throw std::runtime_error("API page limit reached. No changes saved.");
}
template<class T> void fields(T& t,const json& j,Side side){
    t.side=side;t.id=j.at("id").get<std::int64_t>();t.item=j.at("item_id").get<std::int64_t>();t.price=j.at("price").get<Coin>();t.created=parseTime(j.at("created").get<std::string>());
    if(t.id<=0||t.item<=0||t.price<=0||t.price>1000000000000LL)throw std::runtime_error("Invalid transaction data.");
}
void qtyCheck(Coin q,Coin price){if(q<=0||q>1000000||price>1000000000000000LL/q)throw std::runtime_error("Invalid transaction quantity.");}
}
Time now(){return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
std::string utc(Time t){if(!t)return "Never";std::time_t val=static_cast<std::time_t>(t);std::tm result{};if(gmtime_s(&result,&val)!=0)return "Invalid";char buf[32];std::strftime(buf,sizeof(buf),"%Y-%m-%d %H:%M UTC",&result);return buf;}
std::string money(Coin x){
    bool negative=x<0;auto v=negative?static_cast<std::uint64_t>(-(x+1))+1:static_cast<std::uint64_t>(x);
    std::ostringstream s;if(negative)s<<'-';
    s<<v/10000<<"g "<<std::setw(2)<<std::setfill('0')<<(v/100)%100<<"s "<<std::setw(2)<<v%100<<"c";return s.str();
}
std::string Api::account(){
    auto j=request("/v2/account",key_,stop_).data;
    auto id=j.at("id").get<std::string>();
    if(id.empty())throw std::runtime_error("Account ID unavailable.");
    return id;
}
Poll Api::poll(){
    Poll result;

    std::map<std::string,bool> currentKeys;
    for(auto side:{Buy,Sell}) {
        auto rows=paginate(std::string("/v2/commerce/transactions/current/")+(side==Buy?"buys":"sells"),key_,stop_);
        for(auto& j:rows){Order o;fields(o,j,side);o.remaining=j.at("quantity").get<Coin>();qtyCheck(o.remaining,o.price);o.key=orderKey(o);
            if(!currentKeys.emplace(o.key,true).second)throw std::runtime_error("Duplicate order. Will retry.");
            result.current.push_back(std::move(o));}
    }
    std::map<std::string,int> occurrences;
    for(auto side:{Buy,Sell}){
        auto rows=paginate(std::string("/v2/commerce/transactions/history/")+(side==Buy?"buys":"sells"),key_,stop_);
        for(auto& j:rows){Trade t;fields(t,j,side);t.qty=j.at("quantity").get<Coin>();qtyCheck(t.qty,t.price);t.purchased=parseTime(j.at("purchased").get<std::string>());
            auto prefix=orderKey(t)+":"+std::to_string(t.item)+":"+std::to_string(t.price)+":"+std::to_string(t.purchased)+":"+std::to_string(t.qty);
            t.key=prefix+":"+std::to_string(++occurrences[prefix]);result.history.push_back(std::move(t));}
    }
    return result;
}
std::map<std::int64_t,std::string> Api::items(const std::vector<std::int64_t>& ids){
    std::map<std::int64_t,std::string> result;
    for(std::size_t i=0;i<ids.size();i+=100){
        std::string p="/v2/items?lang=en&ids=";
        for(std::size_t k=i;k<std::min(ids.size(),i+100);++k){if(k!=i)p+=',';p+=std::to_string(ids[k]);}
        auto rows=request(p,"",stop_).data;
        if(!rows.is_array())throw std::runtime_error("Item names unavailable.");
        for(auto& r:rows)result[r.at("id").get<std::int64_t>()]=r.at("name").get<std::string>();
    }
    return result;
}
std::string readKey(const std::filesystem::path& p){
    if(!std::filesystem::exists(p))return {};
    std::ifstream in(p,std::ios::binary);
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)),{});
    if(bytes.empty()||bytes.size()>65536)throw std::runtime_error("Can't read the saved API key.");
    DATA_BLOB input{static_cast<DWORD>(bytes.size()),bytes.data()},output{};
    if(!CryptUnprotectData(&input,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&output))throw std::runtime_error("Can't decrypt the API key.");
    std::string result(reinterpret_cast<char*>(output.pbData),output.cbData);
    SecureZeroMemory(output.pbData,output.cbData);LocalFree(output.pbData);return result;
}
void saveKey(const std::filesystem::path& p,const std::string& key){
    if(key.empty()){std::filesystem::remove(p);return;}
    DATA_BLOB input{static_cast<DWORD>(key.size()),reinterpret_cast<BYTE*>(const_cast<char*>(key.data()))},output{};
    if(!CryptProtectData(&input,L"GW2 TP Tracker API key",nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&output))throw std::runtime_error("Can't encrypt the API key.");
    auto tmp=p;tmp+=L".tmp";
    std::ofstream out(tmp,std::ios::binary|std::ios::trunc);
    out.write(reinterpret_cast<const char*>(output.pbData),output.cbData);LocalFree(output.pbData);out.close();
    if(!out)throw std::runtime_error("Can't save the API key.");
    if(!MoveFileExW(tmp.c_str(),p.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))throw std::runtime_error("Can't replace the API key.");
}
}
