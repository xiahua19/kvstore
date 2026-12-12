#pragma once

// A small JSON builder for the HTTP API. It only writes JSON; the API takes
// its inputs from query strings and raw bodies, so nothing needs to parse.

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kvstore {

class Json {
public:
    // A null value, to be assigned to.
    Json() = default;
    static Json Object() { return Json(Type::kObject); }
    static Json Array() { return Json(Type::kArray); }

    // For an object: the member `key`, added if absent. `key` is copied.
    Json& operator[](std::string_view key) &;
    // For an array: appends `value`.
    void Push(Json value) &;

    Json& operator=(bool value);
    Json& operator=(int64_t value);
    Json& operator=(uint64_t value);
    Json& operator=(int value);
    Json& operator=(double value);
    Json& operator=(std::string_view value);
    Json& operator=(const char* value);
    Json& operator=(std::string value);

    std::string Dump() const;

private:
    enum class Type : uint8_t {
        kNull,
        kBool,
        kInteger,
        kDouble,
        kString,
        kObject,
        kArray
    };

    explicit Json(Type type) : type_(type) {}

    void Append(std::string& out) const;

    Type type_ = Type::kNull;
    bool bool_ = false;
    int64_t integer_ = 0;
    double double_ = 0.0;
    std::string string_;
    std::vector<std::pair<std::string, Json>> members_;
    std::vector<Json> elements_;
};

// Appends `text` to `out` as a JSON string literal.
void AppendJsonString(std::string& out, std::string_view text);

}  // namespace kvstore
