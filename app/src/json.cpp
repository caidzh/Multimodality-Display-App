#include "mmd/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <stdexcept>

namespace mmd::json {
namespace {

[[noreturn]] void TypeError(const char* expected) {
  throw std::runtime_error(std::string("JSON value is not ") + expected);
}

void AppendUtf8(std::string& out, std::uint32_t codepoint) {
  if (codepoint <= 0x7fU) {
    out.push_back(static_cast<char>(codepoint));
  } else if (codepoint <= 0x7ffU) {
    out.push_back(static_cast<char>(0xc0U | (codepoint >> 6U)));
    out.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
  } else if (codepoint <= 0xffffU) {
    out.push_back(static_cast<char>(0xe0U | (codepoint >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
    out.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
  } else {
    out.push_back(static_cast<char>(0xf0U | (codepoint >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3fU)));
    out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
    out.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
  }
}

class Parser {
 public:
  explicit Parser(std::string_view input) : input_(input) {}

  Value ParseDocument() {
    SkipWhitespace();
    Value result = ParseValue();
    SkipWhitespace();
    if (position_ != input_.size()) Error("trailing characters");
    return result;
  }

 private:
  [[noreturn]] void Error(std::string_view message) const {
    throw std::runtime_error("JSON parse error at byte " + std::to_string(position_) +
                             ": " + std::string(message));
  }

  void SkipWhitespace() {
    while (position_ < input_.size()) {
      const char c = input_[position_];
      if (c != ' ' && c != '\n' && c != '\r' && c != '\t') break;
      ++position_;
    }
  }

  bool Consume(char expected) {
    if (position_ < input_.size() && input_[position_] == expected) {
      ++position_;
      return true;
    }
    return false;
  }

  void Expect(char expected) {
    if (!Consume(expected)) Error(std::string("expected '") + expected + "'");
  }

  Value ParseValue() {
    if (position_ >= input_.size()) Error("expected a value");
    switch (input_[position_]) {
      case 'n': return ParseLiteral("null", Value{});
      case 't': return ParseLiteral("true", Value(true));
      case 'f': return ParseLiteral("false", Value(false));
      case '"': return Value(ParseString());
      case '[': return Value(ParseArray());
      case '{': return Value(ParseObject());
      default:
        if (input_[position_] == '-' || (input_[position_] >= '0' && input_[position_] <= '9')) {
          return ParseNumber();
        }
        Error("unexpected character");
    }
  }

  Value ParseLiteral(std::string_view literal, Value result) {
    if (input_.substr(position_, literal.size()) != literal) Error("invalid literal");
    position_ += literal.size();
    return result;
  }

  std::uint32_t ParseHex4() {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
      if (position_ >= input_.size()) Error("truncated Unicode escape");
      const char c = input_[position_++];
      value <<= 4U;
      if (c >= '0' && c <= '9') value |= static_cast<std::uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') value |= static_cast<std::uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') value |= static_cast<std::uint32_t>(c - 'A' + 10);
      else Error("invalid Unicode escape");
    }
    return value;
  }

  std::string ParseString() {
    Expect('"');
    std::string result;
    while (position_ < input_.size()) {
      const unsigned char c = static_cast<unsigned char>(input_[position_++]);
      if (c == '"') return result;
      if (c < 0x20U) Error("unescaped control character");
      if (c != '\\') {
        result.push_back(static_cast<char>(c));
        continue;
      }
      if (position_ >= input_.size()) Error("truncated escape");
      const char escaped = input_[position_++];
      switch (escaped) {
        case '"': result.push_back('"'); break;
        case '\\': result.push_back('\\'); break;
        case '/': result.push_back('/'); break;
        case 'b': result.push_back('\b'); break;
        case 'f': result.push_back('\f'); break;
        case 'n': result.push_back('\n'); break;
        case 'r': result.push_back('\r'); break;
        case 't': result.push_back('\t'); break;
        case 'u': {
          std::uint32_t cp = ParseHex4();
          if (cp >= 0xd800U && cp <= 0xdbffU) {
            if (position_ + 2U > input_.size() || input_[position_] != '\\' || input_[position_ + 1U] != 'u') {
              Error("high surrogate without low surrogate");
            }
            position_ += 2U;
            const std::uint32_t low = ParseHex4();
            if (low < 0xdc00U || low > 0xdfffU) Error("invalid low surrogate");
            cp = 0x10000U + ((cp - 0xd800U) << 10U) + (low - 0xdc00U);
          } else if (cp >= 0xdc00U && cp <= 0xdfffU) {
            Error("unexpected low surrogate");
          }
          AppendUtf8(result, cp);
          break;
        }
        default: Error("invalid escape");
      }
    }
    Error("unterminated string");
  }

  Value::Array ParseArray() {
    Expect('[');
    SkipWhitespace();
    Value::Array values;
    if (Consume(']')) return values;
    for (;;) {
      SkipWhitespace();
      values.push_back(ParseValue());
      SkipWhitespace();
      if (Consume(']')) return values;
      Expect(',');
      SkipWhitespace();
    }
  }

  Value::Object ParseObject() {
    Expect('{');
    SkipWhitespace();
    Value::Object values;
    if (Consume('}')) return values;
    for (;;) {
      if (position_ >= input_.size() || input_[position_] != '"') Error("expected object key");
      std::string key = ParseString();
      SkipWhitespace();
      Expect(':');
      SkipWhitespace();
      auto [unused, inserted] = values.emplace(std::move(key), ParseValue());
      (void)unused;
      if (!inserted) Error("duplicate object key");
      SkipWhitespace();
      if (Consume('}')) return values;
      Expect(',');
      SkipWhitespace();
    }
  }

  Value ParseNumber() {
    const std::size_t start = position_;
    Consume('-');
    if (Consume('0')) {
      if (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9') {
        Error("leading zero in number");
      }
    } else {
      if (position_ >= input_.size() || input_[position_] < '1' || input_[position_] > '9') Error("invalid number");
      while (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9') ++position_;
    }
    bool floating = false;
    if (Consume('.')) {
      floating = true;
      if (position_ >= input_.size() || input_[position_] < '0' || input_[position_] > '9') Error("invalid fraction");
      while (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9') ++position_;
    }
    if (position_ < input_.size() && (input_[position_] == 'e' || input_[position_] == 'E')) {
      floating = true;
      ++position_;
      if (position_ < input_.size() && (input_[position_] == '+' || input_[position_] == '-')) ++position_;
      if (position_ >= input_.size() || input_[position_] < '0' || input_[position_] > '9') Error("invalid exponent");
      while (position_ < input_.size() && input_[position_] >= '0' && input_[position_] <= '9') ++position_;
    }
    const std::string_view token = input_.substr(start, position_ - start);
    if (!floating) {
      std::int64_t integer = 0;
      const auto [end, ec] = std::from_chars(token.data(), token.data() + token.size(), integer);
      if (ec == std::errc{} && end == token.data() + token.size()) return Value(integer);
      if (ec == std::errc::result_out_of_range) Error("integer out of range");
      Error("invalid integer");
    }
    std::string copy(token);
    char* end = nullptr;
    const double number = std::strtod(copy.c_str(), &end);
    if (end != copy.c_str() + copy.size() || !std::isfinite(number)) Error("number out of range");
    return Value(number);
  }

  std::string_view input_;
  std::size_t position_{};
};

}  // namespace

bool Value::IsNull() const { return std::holds_alternative<std::nullptr_t>(value_); }
bool Value::IsBool() const { return std::holds_alternative<bool>(value_); }
bool Value::IsNumber() const { return std::holds_alternative<std::int64_t>(value_) || std::holds_alternative<double>(value_); }
bool Value::IsString() const { return std::holds_alternative<std::string>(value_); }
bool Value::IsArray() const { return std::holds_alternative<Array>(value_); }
bool Value::IsObject() const { return std::holds_alternative<Object>(value_); }
bool Value::AsBool() const { if (!IsBool()) TypeError("a boolean"); return std::get<bool>(value_); }
std::int64_t Value::AsInt() const {
  if (const auto* integer = std::get_if<std::int64_t>(&value_)) return *integer;
  // INT64_MAX rounds up to 2^63 as a double, so an inclusive comparison
  // against static_cast<double>(INT64_MAX) would admit an out-of-range cast.
  constexpr double kInt64Min = -9'223'372'036'854'775'808.0;
  constexpr double kInt64MaxExclusive = 9'223'372'036'854'775'808.0;
  if (const auto* number = std::get_if<double>(&value_); number && std::trunc(*number) == *number &&
      *number >= kInt64Min && *number < kInt64MaxExclusive) return static_cast<std::int64_t>(*number);
  TypeError("an integer");
}
double Value::AsDouble() const {
  if (const auto* integer = std::get_if<std::int64_t>(&value_)) return static_cast<double>(*integer);
  if (const auto* number = std::get_if<double>(&value_)) return *number;
  TypeError("a number");
}
const std::string& Value::AsString() const { if (!IsString()) TypeError("a string"); return std::get<std::string>(value_); }
const Value::Array& Value::AsArray() const { if (!IsArray()) TypeError("an array"); return std::get<Array>(value_); }
const Value::Object& Value::AsObject() const { if (!IsObject()) TypeError("an object"); return std::get<Object>(value_); }
const Value& Value::At(std::string_view key) const {
  const auto& object = AsObject();
  const auto it = object.find(key);
  if (it == object.end()) throw std::runtime_error("missing JSON field: " + std::string(key));
  return it->second;
}
const Value* Value::Find(std::string_view key) const {
  const auto& object = AsObject();
  const auto it = object.find(key);
  return it == object.end() ? nullptr : &it->second;
}

Value Parse(std::string_view input) { return Parser(input).ParseDocument(); }

std::string Escape(std::string_view input) {
  std::string result;
  result.reserve(input.size() + 2U);
  for (const unsigned char c : input) {
    switch (c) {
      case '"': result += "\\\""; break;
      case '\\': result += "\\\\"; break;
      case '\b': result += "\\b"; break;
      case '\f': result += "\\f"; break;
      case '\n': result += "\\n"; break;
      case '\r': result += "\\r"; break;
      case '\t': result += "\\t"; break;
      default:
        if (c < 0x20U) {
          constexpr char hex[] = "0123456789abcdef";
          result += "\\u00";
          result.push_back(hex[c >> 4U]);
          result.push_back(hex[c & 0x0fU]);
        } else {
          result.push_back(static_cast<char>(c));
        }
    }
  }
  return result;
}

}  // namespace mmd::json
