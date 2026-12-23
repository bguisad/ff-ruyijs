#include "runtime/runtime.h"
#include "runtime/runtime_internal.h"
#include "runtime/exception_capture.h"
#include "runtime_assets.h"
#include <cstdio>
#include <cstring>
#include "jsapi.h"
#include "js/CallAndConstruct.h"
#include "js/CompilationAndEvaluation.h"
#include "js/JSON.h"
#include "js/PropertyAndElement.h"
#include "js/SourceText.h"
#include "js/String.h"
#include "js/ValueArray.h"

namespace ruyijs {
namespace {
void SkipJsonWhitespace(const std::string& input, size_t* pos) {
  while (*pos < input.size()) {
    char c = input[*pos];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++(*pos);
    else break;
  }
}

bool SkipJsonString(const std::string& input, size_t* pos) {
  if (*pos >= input.size() || input[*pos] != '"') return false;
  ++(*pos);
  while (*pos < input.size()) {
    char c = input[*pos];
    if (c == '\\') {
      *pos += 2;
      if (*pos > input.size()) return false;
      continue;
    }
    if (c == '"') {
      ++(*pos);
      return true;
    }
    ++(*pos);
  }
  return false;
}

bool SkipJsonValue(const std::string& input, size_t* pos) {
  SkipJsonWhitespace(input, pos);
  if (*pos >= input.size()) return false;
  char c = input[*pos];
  if (c == '"') return SkipJsonString(input, pos);
  if (c == '{' || c == '[') {
    int depth = 0;
    while (*pos < input.size()) {
      char ch = input[*pos];
      if (ch == '"') {
        if (!SkipJsonString(input, pos)) return false;
        continue;
      }
      if (ch == '{' || ch == '[') ++depth;
      else if (ch == '}' || ch == ']') {
        if (--depth == 0) {
          ++(*pos);
          return true;
        }
      }
      ++(*pos);
    }
    return false;
  }
  size_t start = *pos;
  while (*pos < input.size()) {
    char ch = input[*pos];
    if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' ||
        ch == ',' || ch == '}' || ch == ']') break;
    ++(*pos);
  }
  return *pos > start;
}

bool FindTopLevelJsonField(const std::string& input, const char* target,
                           std::string* rawValue) {
  size_t pos = 0;
  SkipJsonWhitespace(input, &pos);
  if (pos >= input.size() || input[pos] != '{') return false;
  ++pos;
  const size_t targetLen = std::strlen(target);
  while (pos < input.size()) {
    SkipJsonWhitespace(input, &pos);
    if (pos >= input.size() || input[pos] == '}') return false;
    size_t keyStart = pos;
    if (!SkipJsonString(input, &pos)) return false;
    size_t keyEnd = pos;
    bool matches = (keyEnd - keyStart == targetLen + 2) &&
                   input.compare(keyStart + 1, targetLen, target) == 0;
    SkipJsonWhitespace(input, &pos);
    if (pos >= input.size() || input[pos] != ':') return false;
    ++pos;
    SkipJsonWhitespace(input, &pos);
    size_t valStart = pos;
    if (!SkipJsonValue(input, &pos)) return false;
    if (matches) {
      rawValue->assign(input, valStart, pos - valStart);
      return true;
    }
    SkipJsonWhitespace(input, &pos);
    if (pos >= input.size()) return false;
    if (input[pos] == ',') {
      ++pos;
      continue;
    }
    return false;
  }
  return false;
}

bool IsJsonNumberLiteral(const std::string& s) {
  if (s.empty()) return false;
  size_t i = 0;
  if (s[i] == '-') ++i;
  if (i >= s.size()) return false;
  if (s[i] == '0') {
    ++i;
  } else if (s[i] >= '1' && s[i] <= '9') {
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
  } else {
    return false;
  }
  if (i < s.size() && s[i] == '.') {
    ++i;
    if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
  }
  if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
    ++i;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
    if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
  }
  return i == s.size();
}

void AppendJsonEscaped(std::string* out, const std::string& text, size_t maxBytes) {
  out->push_back('"');
  size_t limit = text.size() < maxBytes ? text.size() : maxBytes;
  while (limit && limit < text.size() &&
         (static_cast<unsigned char>(text[limit]) & 0xc0) == 0x80)
    --limit;
  for (size_t i = 0; i < limit; ++i) {
    unsigned char ch = static_cast<unsigned char>(text[i]);
    switch (ch) {
      case '"':  out->append("\\\""); break;
      case '\\': out->append("\\\\"); break;
      case '\b': out->append("\\b"); break;
      case '\f': out->append("\\f"); break;
      case '\n': out->append("\\n"); break;
      case '\r': out->append("\\r"); break;
      case '\t': out->append("\\t"); break;
      default:
        if (ch < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", ch);
          out->append(buf);
        } else {
          out->push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  out->push_back('"');
}
}  // namespace

std::string ExtractRequestIdJson(const std::string& frame) {
  std::string raw;
  if (!FindTopLevelJsonField(frame, "id", &raw) || raw.empty()) return "null";
  if ((raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') ||
      IsJsonNumberLiteral(raw))
    return raw;
  return "null";
}

std::string ExtractRequestOp(const std::string& frame) {
  std::string raw;
  if (!FindTopLevelJsonField(frame, "op", &raw)) return "";
  if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"') return "";
  if (raw.find('\\') != std::string::npos) return "";
  return raw.substr(1, raw.size() - 2);
}

std::string EncodeFallbackErrorFrame(const std::string& idJson,
                                     const ExceptionReport& report) {
  std::string out;
  out.reserve(128 + report.name.size() + report.message.size() + report.stack.size());
  out.append("{\"id\":");
  out.append(idJson.empty() ? "null" : idJson);
  out.append(",\"ok\":false,\"error\":{\"name\":");
  AppendJsonEscaped(&out, report.name.empty() ? "Error" : report.name, 256);
  out.append(",\"message\":");
  AppendJsonEscaped(&out, report.message, 4096);
  out.append(",\"stack\":");
  AppendJsonEscaped(&out, report.stack, 16384);
  out.append("}}");
  return out;
}

std::string EncodeFallbackOkUndefinedFrame(const std::string& idJson) {
  std::string out("{\"id\":");
  out.append(idJson.empty() ? "null" : idJson);
  out.append(",\"ok\":true,\"value\":{\"type\":\"undefined\"}}");
  return out;
}

bool InitCodec(JSContext* cx, JS::MutableHandleObject codec) {
  JS::CompileOptions options(cx);
  options.setFileAndLine("ruyijs:codec", 1);
  JS::SourceText<mozilla::Utf8Unit> source;
  if (!source.init(cx, kCodecSource, sizeof(kCodecSource) - 1,
                   JS::SourceOwnership::Borrowed)) return false;
  JS::RootedValue result(cx);
  if (!JS::Evaluate(cx, options, source, &result) || !result.isObject())
    return false;
  codec.set(&result.toObject());
  return true;
}

bool ParseRequest(JSContext* cx, const std::string& input,
                  JS::MutableHandleObject request) {
  JS::RootedString text(cx, JS_NewStringCopyUTF8N(cx,
      JS::UTF8Chars(input.data(), input.size())));
  JS::RootedValue value(cx);
  if (!text || !JS_ParseJSON(cx, text, &value)) return false;
  if (!value.isObject()) {
    JS_ReportErrorASCII(cx, "RPC request must be an object");
    return false;
  }
  request.set(&value.toObject());
  return true;
}

bool StringProperty(JSContext* cx, JS::HandleObject object, const char* key,
                    std::string* output, const char* fallback) {
  JS::RootedValue value(cx);
  if (!JS_GetProperty(cx, object, key, &value)) return false;
  if (value.isUndefined() && fallback) {
    *output = fallback;
    return true;
  }
  if (!value.isString()) {
    JS_ReportErrorASCII(cx, "RPC field %s must be a string", key);
    return false;
  }
  JS::RootedString text(cx, value.toString());
  return ToUTF8(cx, text, output);
}

bool EncodeReply(JSContext* cx, JS::HandleObject codec, JS::HandleValue id,
                 bool success, JS::HandleValue value, std::string* output, bool* delivered) {
  JS::RootedValueArray<3> arguments(cx);
  arguments[0].set(id);
  arguments[1].setBoolean(success);
  arguments[2].set(value);
  JS::RootedValue result(cx);
  if (!JS_CallFunctionName(cx, codec, "reply", arguments, &result)) {
    if (!FormatOperationFailure(cx, arguments[2])) return false;
    arguments[1].setBoolean(false);
    success = false;
    if (!JS_CallFunctionName(cx, codec, "reply", arguments, &result)) return false;
  }
  if (!result.isString()) return false;
  JS::RootedString encoded(cx, result.toString());
  if (delivered) *delivered = success;
  return ToUTF8(cx, encoded, output);
}
}
