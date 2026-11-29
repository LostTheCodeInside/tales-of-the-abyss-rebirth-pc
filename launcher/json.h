// A small JSON value for the messages between the page and the launcher: parse() reads what the page sends,
// dump() writes the replies and events. Objects keep their keys in insertion order.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace json
{
    class Value
    {
    public:
        enum class Type
        {
            Null,
            Bool,
            Number,
            String,
            Array,
            Object
        };
        using Array = std::vector<Value>;
        using Object = std::vector<std::pair<std::string, Value>>;

        Value() = default;
        Value(std::nullptr_t) {}
        Value(bool value) : m_type(Type::Bool), m_bool(value) {}
        Value(int value) : m_type(Type::Number), m_number(value) {}
        Value(unsigned value) : m_type(Type::Number), m_number(value) {}
        Value(long value) : m_type(Type::Number), m_number(static_cast<double>(value)) {}
        Value(unsigned long value) : m_type(Type::Number), m_number(static_cast<double>(value)) {}
        Value(long long value) : m_type(Type::Number), m_number(static_cast<double>(value)) {}
        Value(unsigned long long value) : m_type(Type::Number), m_number(static_cast<double>(value)) {}
        Value(double value) : m_type(Type::Number), m_number(value) {}
        Value(const char *value) : m_type(Type::String), m_string(value ? value : "") {}
        Value(std::string value) : m_type(Type::String), m_string(std::move(value)) {}
        Value(std::string_view value) : m_type(Type::String), m_string(value) {}
        Value(Array value) : m_type(Type::Array), m_array(std::move(value)) {}
        Value(Object value) : m_type(Type::Object), m_object(std::move(value)) {}

        static Value array() { return Value(Array{}); }
        static Value object() { return Value(Object{}); }

        Type type() const { return m_type; }
        bool isNull() const { return m_type == Type::Null; }
        bool isString() const { return m_type == Type::String; }
        bool isObject() const { return m_type == Type::Object; }
        bool isArray() const { return m_type == Type::Array; }

        // Typed reads with a fallback for a missing or differently typed value.
        bool boolean(bool fallback = false) const { return m_type == Type::Bool ? m_bool : fallback; }
        double number(double fallback = 0.0) const { return m_type == Type::Number ? m_number : fallback; }
        const std::string &string() const
        {
            static const std::string empty;
            return m_type == Type::String ? m_string : empty;
        }
        const Array &items() const
        {
            static const Array empty;
            return m_type == Type::Array ? m_array : empty;
        }
        const Object &members() const
        {
            static const Object empty;
            return m_type == Type::Object ? m_object : empty;
        }

        // A member of an object; null when absent.
        const Value &operator[](std::string_view key) const
        {
            static const Value null;
            if (m_type == Type::Object)
                for (const auto &[name, value] : m_object)
                    if (name == key)
                        return value;
            return null;
        }

        // Building: set() replaces or appends a member, push() appends to an array.
        Value &set(std::string key, Value value)
        {
            if (m_type != Type::Object)
                *this = object();
            for (auto &[name, existing] : m_object)
                if (name == key)
                {
                    existing = std::move(value);
                    return *this;
                }
            m_object.emplace_back(std::move(key), std::move(value));
            return *this;
        }
        Value &push(Value value)
        {
            if (m_type != Type::Array)
                *this = array();
            m_array.push_back(std::move(value));
            return *this;
        }

    private:
        Type m_type = Type::Null;
        bool m_bool = false;
        double m_number = 0.0;
        std::string m_string;
        Array m_array;
        Object m_object;
    };

    namespace detail
    {
        inline void appendUtf8(std::string &out, uint32_t code)
        {
            if (code < 0x80u)
                out += static_cast<char>(code);
            else if (code < 0x800u)
            {
                out += static_cast<char>(0xC0u | (code >> 6));
                out += static_cast<char>(0x80u | (code & 0x3Fu));
            }
            else if (code < 0x10000u)
            {
                out += static_cast<char>(0xE0u | (code >> 12));
                out += static_cast<char>(0x80u | ((code >> 6) & 0x3Fu));
                out += static_cast<char>(0x80u | (code & 0x3Fu));
            }
            else
            {
                out += static_cast<char>(0xF0u | (code >> 18));
                out += static_cast<char>(0x80u | ((code >> 12) & 0x3Fu));
                out += static_cast<char>(0x80u | ((code >> 6) & 0x3Fu));
                out += static_cast<char>(0x80u | (code & 0x3Fu));
            }
        }

        class Parser
        {
        public:
            explicit Parser(std::string_view text) : m_text(text) {}

            std::optional<Value> document()
            {
                auto value = parse(0);
                skipSpace();
                if (!value || m_pos != m_text.size())
                    return std::nullopt;
                return value;
            }

        private:
            static constexpr int kMaxDepth = 32;

            void skipSpace()
            {
                while (m_pos < m_text.size() && (m_text[m_pos] == ' ' || m_text[m_pos] == '\t' || m_text[m_pos] == '\n' ||
                                                 m_text[m_pos] == '\r'))
                    ++m_pos;
            }
            bool literal(std::string_view word)
            {
                if (m_text.substr(m_pos, word.size()) != word)
                    return false;
                m_pos += word.size();
                return true;
            }

            std::optional<uint32_t> hex4()
            {
                if (m_pos + 4u > m_text.size())
                    return std::nullopt;
                uint32_t code = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char ch = m_text[m_pos++];
                    code <<= 4;
                    if (ch >= '0' && ch <= '9')
                        code |= static_cast<uint32_t>(ch - '0');
                    else if (ch >= 'a' && ch <= 'f')
                        code |= static_cast<uint32_t>(ch - 'a' + 10);
                    else if (ch >= 'A' && ch <= 'F')
                        code |= static_cast<uint32_t>(ch - 'A' + 10);
                    else
                        return std::nullopt;
                }
                return code;
            }

            std::optional<std::string> string()
            {
                if (m_pos >= m_text.size() || m_text[m_pos] != '"')
                    return std::nullopt;
                ++m_pos;
                std::string out;
                while (m_pos < m_text.size())
                {
                    const char ch = m_text[m_pos++];
                    if (ch == '"')
                        return out;
                    if (static_cast<unsigned char>(ch) < 0x20u)
                        return std::nullopt;
                    if (ch != '\\')
                    {
                        out += ch;
                        continue;
                    }
                    if (m_pos >= m_text.size())
                        return std::nullopt;
                    const char escape = m_text[m_pos++];
                    switch (escape)
                    {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u':
                    {
                        auto code = hex4();
                        if (!code)
                            return std::nullopt;
                        if (*code >= 0xD800u && *code <= 0xDBFFu)
                        {
                            if (!literal("\\u"))
                                return std::nullopt;
                            const auto low = hex4();
                            if (!low || *low < 0xDC00u || *low > 0xDFFFu)
                                return std::nullopt;
                            *code = 0x10000u + ((*code - 0xD800u) << 10) + (*low - 0xDC00u);
                        }
                        else if (*code >= 0xDC00u && *code <= 0xDFFFu)
                            return std::nullopt;
                        appendUtf8(out, *code);
                        break;
                    }
                    default: return std::nullopt;
                    }
                }
                return std::nullopt;
            }

            std::optional<Value> number()
            {
                const size_t start = m_pos;
                if (m_pos < m_text.size() && m_text[m_pos] == '-')
                    ++m_pos;
                while (m_pos < m_text.size() && ((m_text[m_pos] >= '0' && m_text[m_pos] <= '9') || m_text[m_pos] == '.' ||
                                                 m_text[m_pos] == 'e' || m_text[m_pos] == 'E' || m_text[m_pos] == '+' ||
                                                 m_text[m_pos] == '-'))
                    ++m_pos;
                const std::string token(m_text.substr(start, m_pos - start));
                if (token.empty() || token.size() > 32u)
                    return std::nullopt;
                char *end = nullptr;
                const double value = std::strtod(token.c_str(), &end);
                if (!end || *end != '\0')
                    return std::nullopt;
                return Value(value);
            }

            std::optional<Value> parse(int depth)
            {
                if (depth > kMaxDepth)
                    return std::nullopt;
                skipSpace();
                if (m_pos >= m_text.size())
                    return std::nullopt;
                const char ch = m_text[m_pos];
                if (ch == '{')
                {
                    ++m_pos;
                    Value object = Value::object();
                    skipSpace();
                    if (m_pos < m_text.size() && m_text[m_pos] == '}')
                    {
                        ++m_pos;
                        return object;
                    }
                    for (;;)
                    {
                        skipSpace();
                        auto key = string();
                        skipSpace();
                        if (!key || m_pos >= m_text.size() || m_text[m_pos++] != ':')
                            return std::nullopt;
                        auto value = parse(depth + 1);
                        if (!value)
                            return std::nullopt;
                        object.set(std::move(*key), std::move(*value));
                        skipSpace();
                        if (m_pos >= m_text.size())
                            return std::nullopt;
                        const char next = m_text[m_pos++];
                        if (next == '}')
                            return object;
                        if (next != ',')
                            return std::nullopt;
                    }
                }
                if (ch == '[')
                {
                    ++m_pos;
                    Value array = Value::array();
                    skipSpace();
                    if (m_pos < m_text.size() && m_text[m_pos] == ']')
                    {
                        ++m_pos;
                        return array;
                    }
                    for (;;)
                    {
                        auto value = parse(depth + 1);
                        if (!value)
                            return std::nullopt;
                        array.push(std::move(*value));
                        skipSpace();
                        if (m_pos >= m_text.size())
                            return std::nullopt;
                        const char next = m_text[m_pos++];
                        if (next == ']')
                            return array;
                        if (next != ',')
                            return std::nullopt;
                    }
                }
                if (ch == '"')
                {
                    auto text = string();
                    return text ? std::optional<Value>(Value(std::move(*text))) : std::nullopt;
                }
                if (literal("true"))
                    return Value(true);
                if (literal("false"))
                    return Value(false);
                if (literal("null"))
                    return Value();
                return number();
            }

            std::string_view m_text;
            size_t m_pos = 0;
        };

        inline void dumpString(std::string &out, const std::string &text)
        {
            out += '"';
            for (const char ch : text)
            {
                switch (ch)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (static_cast<unsigned char>(ch) < 0x20u)
                    {
                        char escaped[8];
                        std::snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(ch)));
                        out += escaped;
                    }
                    else
                        out += ch;
                }
            }
            out += '"';
        }

        inline void dump(std::string &out, const Value &value)
        {
            switch (value.type())
            {
            case Value::Type::Null: out += "null"; break;
            case Value::Type::Bool: out += value.boolean() ? "true" : "false"; break;
            case Value::Type::Number:
            {
                const double number = value.number();
                char text[32];
                if (number == static_cast<double>(static_cast<long long>(number)) && number > -9.0e15 && number < 9.0e15)
                    std::snprintf(text, sizeof(text), "%lld", static_cast<long long>(number));
                else if (number != number || number - number != 0.0) // NaN or infinity: not JSON
                    std::snprintf(text, sizeof(text), "null");
                else
                    std::snprintf(text, sizeof(text), "%.17g", number);
                out += text;
                break;
            }
            case Value::Type::String: dumpString(out, value.string()); break;
            case Value::Type::Array:
            {
                out += '[';
                bool first = true;
                for (const Value &item : value.items())
                {
                    if (!first)
                        out += ',';
                    first = false;
                    dump(out, item);
                }
                out += ']';
                break;
            }
            case Value::Type::Object:
            {
                out += '{';
                bool first = true;
                for (const auto &[key, item] : value.members())
                {
                    if (!first)
                        out += ',';
                    first = false;
                    dumpString(out, key);
                    out += ':';
                    dump(out, item);
                }
                out += '}';
                break;
            }
            }
        }
    }

    // Strict JSON (RFC 8259) of at most 32 levels; nullopt for anything else.
    inline std::optional<Value> parse(std::string_view text) { return detail::Parser(text).document(); }

    // The strings must be UTF-8: the launcher converts what it did not write itself (util.h: bytesToUtf8).
    inline std::string dump(const Value &value)
    {
        std::string out;
        detail::dump(out, value);
        return out;
    }
}
