#include "json.hpp"
#include <charconv>
#include <limits>
#include <string_view>

namespace pis {
namespace {
[[noreturn]] void invalid() { throw std::invalid_argument("invalid JSON"); }
void quote(std::string& out,const std::string& s) {
    static const char hex[]="0123456789abcdef";
    out.push_back('"');
    for (unsigned char c:s) {
        if (c=='"' || c=='\\') { out.push_back('\\'); out.push_back(c); }
        else if (c<32) { out+="\\u00"; out.push_back(hex[c>>4]); out.push_back(hex[c&15]); }
        else out.push_back(c);
    }
    out.push_back('"');
}
class Parser {
    std::string_view s;
    size_t i=0;
    char peek() const { return i<s.size() ? s[i] : 0; }
    void space() { while (i<s.size() && (s[i]==' ' || s[i]=='\r' || s[i]=='\n' || s[i]=='\t')) ++i; }
    bool take(char c) { if (peek()!=c) return false; ++i; return true; }
    void need(char c) { if (!take(c)) invalid(); }
    unsigned hex4() {
        unsigned n=0;
        for (int j=0;j<4;++j) {
            unsigned char c=peek(); ++i;
            int d=c>='0' && c<='9' ? c-'0' : (c|32)>='a' && (c|32)<='f' ? (c|32)-'a'+10 : -1;
            if (d<0) invalid();
            n=(n<<4)+d;
        }
        return n;
    }
    std::string string() {
        need('"');
        std::string out;
        while (!take('"')) {
            unsigned char c=peek();
            if (c<32) invalid();
            ++i;
            if (c!='\\') { out+=char(c); continue; }
            c=peek(); ++i;
            switch(c) {
                case '\\': case '"': case '/': out+=char(c); break;
                case 'b': out+='\b'; break;
                case 'f': out+='\f'; break;
                case 'n': out+='\n'; break;
                case 'r': out+='\r'; break;
                case 't': out+='\t'; break;
                case 'u': {
                    unsigned n=hex4();
                    if (n>=0xd800 && n<=0xdbff) {
                        need('\\'); need('u'); unsigned low=hex4();
                        if (low<0xdc00 || low>0xdfff) invalid();
                        n=0x10000+((n-0xd800)<<10)+(low-0xdc00);
                    } else if (n>=0xdc00 && n<=0xdfff) invalid();
                    if (n<128) out+=char(n);
                    else {
                        if (n>=0x10000) { out+=char(0xf0|(n>>18)); out+=char(0x80|((n>>12)&63)); }
                        else if (n>=0x800) out+=char(0xe0|(n>>12));
                        else out+=char(0xc0|(n>>6));
                        if (n>=0x800) out+=char(0x80|((n>>6)&63));
                        out+=char(0x80|(n&63));
                    }
                    break;
                }
                default: invalid();
            }
        }
        return out;
    }
    Json value(int depth) {
        space();
        if (depth>48) invalid();
        if (peek()=='"') return string();
        if (take('{')) {
            Obj obj; space();
            if (!take('}')) for (;;) {
                space(); auto key=string(); space(); need(':');
                if (!obj.emplace(std::move(key),value(depth+1)).second) invalid();
                space(); if (take('}')) break; need(',');
            }
            return obj;
        }
        if (take('[')) {
            Arr a; space();
            if (!take(']')) for (;;) {
                a.push_back(value(depth+1)); space(); if (take(']')) break; need(',');
            }
            return a;
        }
        if (s.substr(i,4)=="null") { i+=4; return nullptr; }
        if (s.substr(i,4)=="true") { i+=4; return true; }
        if (s.substr(i,5)=="false") { i+=5; return false; }
        size_t start=i;
        take('-');
        if (!take('0')) {
            if (peek()<'1' || peek()>'9') invalid();
            while (peek()>='0' && peek()<='9') ++i;
        }
        int64_t n;
        if (std::from_chars(s.data()+start,s.data()+i,n).ec!=std::errc{}) invalid();
        return n;
    }
public:
    explicit Parser(std::string_view s):s(s){}
    Json parse() { Json v=value(0); space(); if (i!=s.size()) invalid(); return v; }
};
}
const Json& Json::at(const std::string& k) const {
    const auto* o=std::get_if<Object>(&value_);
    if (!o || !o->count(k)) throw std::invalid_argument("missing field: "+k);
    return o->at(k);
}
const std::string& Json::str() const {
    if (auto p=std::get_if<std::string>(&value_)) return *p;
    invalid();
}
int64_t Json::number() const { if (auto p=std::get_if<int64_t>(&value_)) return *p; invalid(); }
int Json::integer() const {
    auto n=number();
    if (n<INT32_MIN || n>INT32_MAX) invalid();
    return static_cast<int>(n);
}
const Arr& Json::array() const { if (auto p=std::get_if<Array>(&value_)) return *p; invalid(); }
std::string Json::dump() const {
    if (null()) return "null";
    if (auto b=std::get_if<bool>(&value_)) return *b?"true":"false";
    if (auto n=std::get_if<int64_t>(&value_)) return std::to_string(*n);
    std::string out;
    if (auto s=std::get_if<std::string>(&value_)) { quote(out,*s); return out; }
    bool first=true;
    if (auto o=std::get_if<Object>(&value_)) {
        out+='{';
        for (const auto& [k,v]:*o) {
            if (!first) out+=',';
            first=false; quote(out,k); out+=':'; out+=v.dump();
        }
        return out+'}';
    }
    out+='[';
    for (auto& v:array()) { if (!first) out+=','; first=false; out+=v.dump(); }
    return out+']';
}
Json Json::parse(const std::string& s) { return Parser(s).parse(); }
}
