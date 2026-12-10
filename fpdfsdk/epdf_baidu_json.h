// Copyright 2026 Baidu Inc. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef FPDFSDK_EPDF_BAIDU_JSON_H_
#define FPDFSDK_EPDF_BAIDU_JSON_H_

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "core/fxcrt/bytestring.h"
#include "core/fxcrt/widestring.h"

namespace epdf_baidu {

struct JsonValue {
  enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };
  Type type = Type::kNull;
  bool boolean = false;
  double number = 0.0;
  WideString string;
  std::vector<JsonValue> array;
  std::map<std::string, JsonValue> object;

  const JsonValue* Get(const char* key) const {
    if (type != Type::kObject) {
      return nullptr;
    }
    auto it = object.find(key);
    return it == object.end() ? nullptr : &it->second;
  }

  std::optional<ByteString> GetUtf8(const char* key) const {
    const JsonValue* v = Get(key);
    if (!v || v->type != Type::kString) {
      return std::nullopt;
    }
    return v->string.ToUTF8();
  }

  std::optional<WideString> GetWide(const char* key) const {
    const JsonValue* v = Get(key);
    if (!v || v->type != Type::kString) {
      return std::nullopt;
    }
    return v->string;
  }

  std::optional<double> GetNumber(const char* key) const {
    const JsonValue* v = Get(key);
    if (!v || v->type != Type::kNumber) {
      return std::nullopt;
    }
    return v->number;
  }

  std::optional<bool> GetBool(const char* key) const {
    const JsonValue* v = Get(key);
    if (!v || v->type != Type::kBool) {
      return std::nullopt;
    }
    return v->boolean;
  }
};

class JsonReader {
 public:
  explicit JsonReader(ByteStringView text) : text_(text) {}

  static std::optional<JsonValue> Parse(ByteStringView text) {
    JsonValue out;
    JsonReader reader(text);
    if (!reader.Read(&out)) {
      return std::nullopt;
    }
    return out;
  }

  bool Read(JsonValue* out) {
    SkipSpace();
    if (!ReadValue(out, 0)) {
      return false;
    }
    SkipSpace();
    return pos_ == text_.GetLength();
  }

 private:
  static constexpr int kMaxDepth = 64;

  void SkipSpace() {
    while (pos_ < text_.GetLength()) {
      const char ch = text_[pos_];
      if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool ReadValue(JsonValue* out, int depth) {
    if (depth > kMaxDepth || pos_ >= text_.GetLength()) {
      return false;
    }
    const char ch = text_[pos_];
    if (ch == '{') {
      return ReadObject(out, depth);
    }
    if (ch == '[') {
      return ReadArray(out, depth);
    }
    if (ch == '"') {
      out->type = JsonValue::Type::kString;
      return ReadString(&out->string);
    }
    if (ch == 't' && pos_ + 4 <= text_.GetLength() &&
        text_.Substr(pos_, 4) == "true") {
      pos_ += 4;
      out->type = JsonValue::Type::kBool;
      out->boolean = true;
      return true;
    }
    if (ch == 'f' && pos_ + 5 <= text_.GetLength() &&
        text_.Substr(pos_, 5) == "false") {
      pos_ += 5;
      out->type = JsonValue::Type::kBool;
      out->boolean = false;
      return true;
    }
    if (ch == 'n' && pos_ + 4 <= text_.GetLength() &&
        text_.Substr(pos_, 4) == "null") {
      pos_ += 4;
      out->type = JsonValue::Type::kNull;
      return true;
    }
    if (ch == '-' || std::isdigit(static_cast<unsigned char>(ch))) {
      return ReadNumber(out);
    }
    return false;
  }

  bool ReadObject(JsonValue* out, int depth) {
    out->type = JsonValue::Type::kObject;
    out->object.clear();
    ++pos_;  // '{'
    SkipSpace();
    if (pos_ < text_.GetLength() && text_[pos_] == '}') {
      ++pos_;
      return true;
    }
    while (pos_ < text_.GetLength()) {
      if (text_[pos_] != '"') {
        return false;
      }
      WideString key;
      if (!ReadString(&key)) {
        return false;
      }
      SkipSpace();
      if (pos_ >= text_.GetLength() || text_[pos_] != ':') {
        return false;
      }
      ++pos_;
      SkipSpace();
      JsonValue val;
      if (!ReadValue(&val, depth + 1)) {
        return false;
      }
      ByteString key_utf8 = key.ToUTF8();
      out->object[std::string(key_utf8.c_str(), key_utf8.GetLength())] =
          std::move(val);
      SkipSpace();
      if (pos_ >= text_.GetLength()) {
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        SkipSpace();
        continue;
      }
      if (text_[pos_] == '}') {
        ++pos_;
        return true;
      }
      return false;
    }
    return false;
  }

  bool ReadArray(JsonValue* out, int depth) {
    out->type = JsonValue::Type::kArray;
    out->array.clear();
    ++pos_;  // '['
    SkipSpace();
    if (pos_ < text_.GetLength() && text_[pos_] == ']') {
      ++pos_;
      return true;
    }
    while (pos_ < text_.GetLength()) {
      JsonValue val;
      if (!ReadValue(&val, depth + 1)) {
        return false;
      }
      out->array.push_back(std::move(val));
      SkipSpace();
      if (pos_ >= text_.GetLength()) {
        return false;
      }
      if (text_[pos_] == ',') {
        ++pos_;
        SkipSpace();
        continue;
      }
      if (text_[pos_] == ']') {
        ++pos_;
        return true;
      }
      return false;
    }
    return false;
  }

  bool ReadHex4(uint32_t* out) {
    if (pos_ + 4 > text_.GetLength()) {
      return false;
    }
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
      const char ch = text_[pos_++];
      value <<= 4;
      if (ch >= '0' && ch <= '9') {
        value |= ch - '0';
      } else if (ch >= 'a' && ch <= 'f') {
        value |= ch - 'a' + 10;
      } else if (ch >= 'A' && ch <= 'F') {
        value |= ch - 'A' + 10;
      } else {
        return false;
      }
    }
    *out = value;
    return true;
  }

  static void AppendUtf8(uint32_t code, std::string* out) {
    if (code < 0x80) {
      *out += static_cast<char>(code);
    } else if (code < 0x800) {
      *out += static_cast<char>(0xC0 | (code >> 6));
      *out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
      *out += static_cast<char>(0xE0 | (code >> 12));
      *out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
      *out += static_cast<char>(0x80 | (code & 0x3F));
    } else {
      *out += static_cast<char>(0xF0 | (code >> 18));
      *out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
      *out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
      *out += static_cast<char>(0x80 | (code & 0x3F));
    }
  }

  bool ReadString(WideString* out) {
    ++pos_;  // '"'
    std::string utf8;
    while (pos_ < text_.GetLength()) {
      const char ch = text_[pos_++];
      if (ch == '"') {
        *out = WideString::FromUTF8(ByteStringView(utf8.c_str(), utf8.size()));
        return true;
      }
      if (ch != '\\') {
        utf8 += ch;
        continue;
      }
      if (pos_ >= text_.GetLength()) {
        return false;
      }
      const char esc = text_[pos_++];
      switch (esc) {
        case '"':
        case '\\':
        case '/':
          utf8 += esc;
          break;
        case 'b':
          utf8 += '\b';
          break;
        case 'f':
          utf8 += '\f';
          break;
        case 'n':
          utf8 += '\n';
          break;
        case 'r':
          utf8 += '\r';
          break;
        case 't':
          utf8 += '\t';
          break;
        case 'u': {
          uint32_t code = 0;
          if (!ReadHex4(&code)) {
            return false;
          }
          if (code >= 0xD800 && code <= 0xDBFF) {
            if (pos_ + 6 <= text_.GetLength() && text_[pos_] == '\\' &&
                text_[pos_ + 1] == 'u') {
              pos_ += 2;
              uint32_t low = 0;
              if (!ReadHex4(&low) || low < 0xDC00 || low > 0xDFFF) {
                return false;
              }
              code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
            }
          }
          AppendUtf8(code, &utf8);
          break;
        }
        default:
          return false;
      }
    }
    return false;
  }

  bool ReadNumber(JsonValue* out) {
    const size_t start = pos_;
    if (pos_ < text_.GetLength() && text_[pos_] == '-') {
      ++pos_;
    }
    bool digits = false;
    while (pos_ < text_.GetLength() &&
           std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
      digits = true;
      ++pos_;
    }
    if (!digits) {
      return false;
    }
    if (pos_ < text_.GetLength() && text_[pos_] == '.') {
      ++pos_;
      bool frac = false;
      while (pos_ < text_.GetLength() &&
             std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
        frac = true;
        ++pos_;
      }
      if (!frac) {
        return false;
      }
    }
    if (pos_ < text_.GetLength() &&
        (text_[pos_] == 'e' || text_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < text_.GetLength() &&
          (text_[pos_] == '+' || text_[pos_] == '-')) {
        ++pos_;
      }
      bool exp = false;
      while (pos_ < text_.GetLength() &&
             std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
        exp = true;
        ++pos_;
      }
      if (!exp) {
        return false;
      }
    }
    ByteString raw(text_.Substr(start, pos_ - start));
    std::string num_str(raw.c_str(), raw.GetLength());
    char* end = nullptr;
    const double val = std::strtod(num_str.c_str(), &end);
    if (!end || end == num_str.c_str() || !std::isfinite(val)) {
      return false;
    }
    out->type = JsonValue::Type::kNumber;
    out->number = val;
    return true;
  }

  ByteStringView text_;
  size_t pos_ = 0;
};

inline void AppendJsonString(std::ostringstream& os, ByteStringView utf8) {
  os << '"';
  for (size_t i = 0; i < utf8.GetLength(); ++i) {
    const unsigned char c = static_cast<unsigned char>(utf8[i]);
    switch (c) {
      case '"':
        os << "\\\"";
        break;
      case '\\':
        os << "\\\\";
        break;
      case '\b':
        os << "\\b";
        break;
      case '\f':
        os << "\\f";
        break;
      case '\n':
        os << "\\n";
        break;
      case '\r':
        os << "\\r";
        break;
      case '\t':
        os << "\\t";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          os << buf;
        } else {
          os << static_cast<char>(c);
        }
        break;
    }
  }
  os << '"';
}

}  // namespace epdf_baidu

#endif  // FPDFSDK_EPDF_BAIDU_JSON_H_
