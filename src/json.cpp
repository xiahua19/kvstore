#include "kvstore/json.h"

#include <cmath>
#include <cstdio>

namespace kvstore {

void AppendJsonString(std::string& out, std::string_view text) {
    out.push_back('"');
    for (const char c : text) {
        switch (c) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char escaped[7];
                    std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
                    out.append(escaped);
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
}

Json& Json::operator[](std::string_view key) & {
    members_.emplace_back(std::string(key), Json());
    return members_.back().second;
}

void Json::Push(Json value) & {
    elements_.push_back(std::move(value));
}

Json& Json::operator=(bool value) {
    type_ = Type::kBool;
    bool_ = value;
    return *this;
}

Json& Json::operator=(int64_t value) {
    type_ = Type::kInteger;
    integer_ = value;
    return *this;
}

Json& Json::operator=(uint64_t value) {
    type_ = Type::kInteger;
    integer_ = static_cast<int64_t>(value);
    return *this;
}

Json& Json::operator=(int value) {
    return *this = static_cast<int64_t>(value);
}

Json& Json::operator=(double value) {
    // Integral doubles print as integers so that byte counts stay exact.
    if (std::isfinite(value) && value == std::floor(value) &&
        std::fabs(value) < 9.0e15) {
        return *this = static_cast<int64_t>(value);
    }
    type_ = Type::kDouble;
    double_ = value;
    return *this;
}

Json& Json::operator=(std::string_view value) {
    type_ = Type::kString;
    string_ = std::string(value);
    return *this;
}

Json& Json::operator=(const char* value) {
    return *this = std::string_view(value);
}

Json& Json::operator=(std::string value) {
    type_ = Type::kString;
    string_ = std::move(value);
    return *this;
}

void Json::Append(std::string& out) const {
    switch (type_) {
        case Type::kNull:
            out.append("null");
            return;
        case Type::kBool:
            out.append(bool_ ? "true" : "false");
            return;
        case Type::kInteger:
            out.append(std::to_string(integer_));
            return;
        case Type::kDouble: {
            char buffer[32];
            std::snprintf(buffer, sizeof(buffer), "%.6g", double_);
            out.append(buffer);
            return;
        }
        case Type::kString:
            AppendJsonString(out, string_);
            return;
        case Type::kObject: {
            out.push_back('{');
            for (size_t i = 0; i < members_.size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                AppendJsonString(out, members_[i].first);
                out.push_back(':');
                members_[i].second.Append(out);
            }
            out.push_back('}');
            return;
        }
        case Type::kArray:
            out.push_back('[');
            for (size_t i = 0; i < elements_.size(); ++i) {
                if (i > 0) {
                    out.push_back(',');
                }
                elements_[i].Append(out);
            }
            out.push_back(']');
    }
}

std::string Json::Dump() const {
    std::string out;
    Append(out);
    return out;
}

}  // namespace kvstore
