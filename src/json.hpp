#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace msstore {

class JsonValue {
public:
    using Array  = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue>;

    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    JsonValue() : data_(std::monostate{}) {}
    JsonValue(std::nullptr_t) : data_(std::monostate{}) {}
    JsonValue(bool b) : data_(b) {}
    JsonValue(int64_t i) : data_(i) {}
    JsonValue(int i) : data_(static_cast<int64_t>(i)) {}
    JsonValue(uint64_t u) : data_(static_cast<int64_t>(u)) {}
    JsonValue(double d) : data_(d) {}
    JsonValue(std::string s) : data_(std::move(s)) {}
    JsonValue(const char* s) : data_(std::string(s ? s : "")) {}
    JsonValue(Array a) : data_(std::move(a)) {}
    JsonValue(Object o) : data_(std::move(o)) {}

    static JsonValue make_array()  { return JsonValue(Array{}); }
    static JsonValue make_object() { return JsonValue(Object{}); }

    Type type() const noexcept { return static_cast<Type>(data_.index()); }
    bool is_bool()   const noexcept { return type() == Type::Bool; }
    bool is_int()    const noexcept { return type() == Type::Int; }
    bool is_double() const noexcept { return type() == Type::Double; }
    bool is_number() const noexcept { return is_int() || is_double(); }
    bool is_string() const noexcept { return type() == Type::String; }
    bool is_array()  const noexcept { return type() == Type::Array; }
    bool is_object() const noexcept { return type() == Type::Object; }

    bool as_bool(bool def = false) const noexcept {
        return is_bool() ? std::get<bool>(data_) : def;
    }
    int64_t as_int(int64_t def = 0) const noexcept {
        if (is_int()) return std::get<int64_t>(data_);
        if (is_double()) return static_cast<int64_t>(std::get<double>(data_));
        return def;
    }
    double as_double(double def = 0.0) const noexcept {
        if (is_double()) return std::get<double>(data_);
        if (is_int()) return static_cast<double>(std::get<int64_t>(data_));
        return def;
    }
    const std::string& as_string() const {
        static const std::string empty;
        return is_string() ? std::get<std::string>(data_) : empty;
    }
    const Array& as_array() const {
        static const Array empty;
        return is_array() ? std::get<Array>(data_) : empty;
    }
    const Object& as_object() const {
        static const Object empty;
        return is_object() ? std::get<Object>(data_) : empty;
    }

    const JsonValue* get(const std::string& key) const {
        if (!is_object()) return nullptr;
        const auto& obj = std::get<Object>(data_);
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }

    JsonValue& operator[](const std::string& key) {
        if (!is_object()) data_ = Object{};
        return std::get<Object>(data_)[key];
    }

    void push_back(JsonValue val) {
        if (!is_array()) data_ = Array{};
        std::get<Array>(data_).push_back(std::move(val));
    }

    static bool parse(std::string_view text, JsonValue& out);
    std::string dump(int indent = 2) const;

private:
    std::variant<std::monostate, bool, int64_t, double, std::string, Array, Object> data_;
};

} // namespace msstore
