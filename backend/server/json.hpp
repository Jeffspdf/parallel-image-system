#pragma once
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pis {
class Json {
public:
    using Object=std::map<std::string,Json>;
    using Array=std::vector<Json>;
private:
    std::variant<std::nullptr_t,bool,int64_t,std::string,Object,Array> value_;
public:
    Json() : value_(nullptr) {}
    Json(std::nullptr_t) : value_(nullptr) {}
    Json(bool b) : value_(b) {}
    template<class T, class=std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T,bool>>>
    Json(T n) : value_(static_cast<int64_t>(n)) {}
    Json(std::string s) : value_(std::move(s)) {}
    Json(const char* s) : value_(std::string(s)) {}
    Json(Array a) : value_(std::move(a)) {}
    Json(Object o) : value_(std::move(o)) {}
    const Json& at(const std::string& key) const;
    const std::string& str() const;
    int64_t number() const;
    int integer() const;
    const Array& array() const;
    bool null() const { return std::holds_alternative<std::nullptr_t>(value_); }
    std::string dump() const;
    static Json parse(const std::string&);
};
using Obj=Json::Object;
using Arr=Json::Array;
}
