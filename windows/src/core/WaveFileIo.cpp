// WaveFileIo.cpp - WAV I/O, session/IR file protocol, manifest & settings JSON,
// and Windows UTF-8 path helpers. Mirrors Sources/WaveIO.swift & Sources/SessionSupport.swift.

#include "WaveFileIo.h"
#include "DspOffline.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace fs = std::filesystem;

namespace ir16 {

// ---------------------------------------------------------------------------
// UTF-8 / Path helpers
// ---------------------------------------------------------------------------
std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string utf8(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

fs::path pathFromUtf8(const std::string& utf8) {
    return fs::path(utf8ToWide(utf8));
}

std::string pathToUtf8(const fs::path& path) {
    return wideToUtf8(path.wstring());
}

std::string executableDirectory() {
    std::wstring buffer(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (len == 0) {
        return pathToUtf8(fs::current_path());
    }
    buffer.resize(len);
    return pathToUtf8(fs::path(buffer).parent_path());
}

// ---------------------------------------------------------------------------
// Binary / File helpers
// ---------------------------------------------------------------------------
namespace {

uint16_t readU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readU64LE(const uint8_t* p) {
    return static_cast<uint64_t>(readU32LE(p)) | (static_cast<uint64_t>(readU32LE(p + 4)) << 32);
}

void appendU16LE(std::vector<uint8_t>& dst, uint16_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFF));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void appendU32LE(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>(v & 0xFF));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void appendAscii(std::vector<uint8_t>& dst, const char* s) {
    while (*s != '\0') {
        dst.push_back(static_cast<uint8_t>(*s++));
    }
}

std::string readTextFileUtf8(const std::string& path) {
    std::ifstream file(pathFromUtf8(path), std::ios::binary);
    if (!file) {
        throw std::runtime_error("无法打开文件: " + path);
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

void writeTextFileAtomic(const std::string& path, const std::string& content) {
    const fs::path target = pathFromUtf8(path);
    std::error_code ec;
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
        if (ec) {
            throw std::runtime_error("无法创建目录: " + pathToUtf8(target.parent_path()));
        }
    }
    const fs::path tempPath = pathFromUtf8(path + ".tmp");
    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            throw std::runtime_error("无法写入临时文件: " + pathToUtf8(tempPath));
        }
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) {
            throw std::runtime_error("写入文件失败: " + pathToUtf8(tempPath));
        }
    }
    if (!MoveFileExW(tempPath.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tempPath, ec);
        throw std::runtime_error("无法保存文件: " + path);
    }
}

struct WaveFormatInfo {
    uint16_t formatCode = 0;
    uint16_t channelCount = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;

    int bytesPerSample() const {
        return std::max(1, static_cast<int>((bitsPerSample + 7) / 8));
    }
};

WaveFormatInfo parseFormatChunk(const uint8_t* data, size_t size) {
    if (size < 16) {
        throw std::runtime_error("fmt chunk is too small.");
    }
    const uint16_t rawFormatCode = readU16LE(data);
    const uint16_t channelCount = readU16LE(data + 2);
    const uint32_t sampleRate = readU32LE(data + 4);
    const uint16_t bitsPerSample = readU16LE(data + 14);

    if (channelCount == 0 || sampleRate == 0 || bitsPerSample == 0) {
        throw std::runtime_error("fmt chunk contains invalid channel count, sample rate, or bit depth.");
    }

    if (rawFormatCode == 0xFFFE) {
        if (size < 40) {
            throw std::runtime_error("WAVE_FORMAT_EXTENSIBLE fmt chunk is too small.");
        }
        const uint16_t extensionSize = readU16LE(data + 16);
        if (extensionSize < 22) {
            throw std::runtime_error("WAVE_FORMAT_EXTENSIBLE extension is incomplete.");
        }
        const uint16_t subFormatCode = readU16LE(data + 24);
        return {subFormatCode, channelCount, sampleRate, bitsPerSample};
    }

    return {rawFormatCode, channelCount, sampleRate, bitsPerSample};
}

// ---------------------------------------------------------------------------
// Minimal self-contained JSON parser/writer (supports strings, numbers, bools, null, arrays, objects)
// ---------------------------------------------------------------------------
struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolVal = false;
    double numVal = 0.0;
    std::string strVal;
    std::vector<JsonValue> arrVal;
    std::map<std::string, JsonValue> objVal;
};

class JsonParser {
public:
    explicit JsonParser(const std::string& src) : src_(src) {}

    JsonValue parse() {
        skipWs();
        // Skip UTF-8 BOM if present
        if (pos_ == 0 && src_.size() >= 3 && static_cast<unsigned char>(src_[0]) == 0xEF &&
            static_cast<unsigned char>(src_[1]) == 0xBB && static_cast<unsigned char>(src_[2]) == 0xBF) {
            pos_ = 3;
            skipWs();
        }
        JsonValue v = parseValue();
        skipWs();
        if (pos_ != src_.size()) {
            throw std::runtime_error("JSON 包含多余尾部字符。");
        }
        return v;
    }

private:
    void skipWs() {
        while (pos_ < src_.size() && (src_[pos_] == ' ' || src_[pos_] == '\t' || src_[pos_] == '\n' || src_[pos_] == '\r')) {
            ++pos_;
        }
    }

    char peek() const {
        if (pos_ >= src_.size()) {
            throw std::runtime_error("JSON 意外结束。");
        }
        return src_[pos_];
    }

    char get() {
        char c = peek();
        ++pos_;
        return c;
    }

    JsonValue parseValue() {
        skipWs();
        const char c = peek();
        if (c == '{') return parseObject();
        if (c == '[') return parseArray();
        if (c == '"') {
            JsonValue v;
            v.type = JsonValue::Type::String;
            v.strVal = parseString();
            return v;
        }
        if (c == 't') {
            expectLiteral("true");
            JsonValue v;
            v.type = JsonValue::Type::Bool;
            v.boolVal = true;
            return v;
        }
        if (c == 'f') {
            expectLiteral("false");
            JsonValue v;
            v.type = JsonValue::Type::Bool;
            v.boolVal = false;
            return v;
        }
        if (c == 'n') {
            expectLiteral("null");
            return JsonValue{};
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber();
        }
        throw std::runtime_error("JSON 语法错误。");
    }

    void expectLiteral(const char* lit) {
        const size_t len = std::strlen(lit);
        if (src_.compare(pos_, len, lit) != 0) {
            throw std::runtime_error("JSON 关键字无效。");
        }
        pos_ += len;
    }

    static void appendUtf8Codepoint(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    uint32_t parseHex4() {
        if (pos_ + 4 > src_.size()) {
            throw std::runtime_error("JSON \\u 转义不完整。");
        }
        uint32_t code = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = src_[pos_++];
            code <<= 4;
            if (c >= '0' && c <= '9') code |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') code |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') code |= static_cast<uint32_t>(c - 'A' + 10);
            else throw std::runtime_error("JSON \\u 转义包含无效十六进制字符。");
        }
        return code;
    }

    std::string parseString() {
        if (get() != '"') {
            throw std::runtime_error("预期字符串起始引号。");
        }
        std::string out;
        while (pos_ < src_.size()) {
            const char c = get();
            if (c == '"') {
                return out;
            }
            if (c == '\\') {
                const char esc = get();
                switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = parseHex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= src_.size() && src_[pos_] == '\\' &&
                        src_[pos_ + 1] == 'u') {
                        pos_ += 2;
                        const uint32_t lo = parseHex4();
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                    }
                    appendUtf8Codepoint(out, cp);
                    break;
                }
                default:
                    throw std::runtime_error("JSON 无效转义字符。");
                }
            } else {
                out.push_back(c);
            }
        }
        throw std::runtime_error("JSON 字符串未闭合。");
    }

    JsonValue parseNumber() {
        const size_t start = pos_;
        if (src_[pos_] == '-') ++pos_;
        while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            ++pos_;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            while (pos_ < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_]))) ++pos_;
        }
        const std::string token = src_.substr(start, pos_ - start);
        char* endPtr = nullptr;
        const double val = std::strtod(token.c_str(), &endPtr);
        if (endPtr != token.c_str() + token.size() || !std::isfinite(val)) {
            throw std::runtime_error("JSON 数字格式错误: " + token);
        }
        JsonValue v;
        v.type = JsonValue::Type::Number;
        v.numVal = val;
        return v;
    }

    JsonValue parseArray() {
        get();  // '['
        JsonValue v;
        v.type = JsonValue::Type::Array;
        skipWs();
        if (peek() == ']') {
            get();
            return v;
        }
        while (true) {
            v.arrVal.push_back(parseValue());
            skipWs();
            const char c = get();
            if (c == ']') break;
            if (c != ',') throw std::runtime_error("JSON 数组缺少逗号。");
        }
        return v;
    }

    JsonValue parseObject() {
        get();  // '{'
        JsonValue v;
        v.type = JsonValue::Type::Object;
        skipWs();
        if (peek() == '}') {
            get();
            return v;
        }
        while (true) {
            skipWs();
            std::string key = parseString();
            skipWs();
            if (get() != ':') throw std::runtime_error("JSON 对象缺少冒号。");
            v.objVal[std::move(key)] = parseValue();
            skipWs();
            const char c = get();
            if (c == '}') break;
            if (c != ',') throw std::runtime_error("JSON 对象缺少逗号。");
        }
        return v;
    }

    const std::string& src_;
    size_t pos_ = 0;
};

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

std::string formatJsonNumber(double value) {
    std::ostringstream ss;
    ss << std::setprecision(15) << value;
    return ss.str();
}

std::string serializeJson(const JsonValue& v, int indent = 0) {
    const std::string pad(static_cast<size_t>(indent), ' ');
    const std::string childPad(static_cast<size_t>(indent + 2), ' ');
    switch (v.type) {
    case JsonValue::Type::Null: return "null";
    case JsonValue::Type::Bool: return v.boolVal ? "true" : "false";
    case JsonValue::Type::Number: return formatJsonNumber(v.numVal);
    case JsonValue::Type::String: return jsonEscape(v.strVal);
    case JsonValue::Type::Array: {
        if (v.arrVal.empty()) return "[]";
        std::string out = "[\n";
        for (size_t i = 0; i < v.arrVal.size(); ++i) {
            out += childPad + serializeJson(v.arrVal[i], indent + 2);
            if (i + 1 < v.arrVal.size()) out += ",";
            out += "\n";
        }
        out += pad + "]";
        return out;
    }
    case JsonValue::Type::Object: {
        if (v.objVal.empty()) return "{}";
        std::string out = "{\n";
        size_t i = 0;
        for (const auto& kv : v.objVal) {
            out += childPad + jsonEscape(kv.first) + " : " + serializeJson(kv.second, indent + 2);
            if (++i < v.objVal.size()) out += ",";
            out += "\n";
        }
        out += pad + "}";
        return out;
    }
    }
    return "null";
}

const JsonValue* findField(const JsonValue& obj, const char* key) {
    if (obj.type != JsonValue::Type::Object) return nullptr;
    auto it = obj.objVal.find(key);
    return it == obj.objVal.end() ? nullptr : &it->second;
}

int requireInt(const JsonValue& obj, const char* key) {
    const JsonValue* v = findField(obj, key);
    if (!v || v->type != JsonValue::Type::Number) {
        throw std::runtime_error(std::string("manifest.json 缺少整数字段: ") + key);
    }
    return static_cast<int>(std::llround(v->numVal));
}

double requireDouble(const JsonValue& obj, const char* key) {
    const JsonValue* v = findField(obj, key);
    if (!v || v->type != JsonValue::Type::Number) {
        throw std::runtime_error(std::string("manifest.json 缺少数值字段: ") + key);
    }
    return v->numVal;
}

std::string requireString(const JsonValue& obj, const char* key) {
    const JsonValue* v = findField(obj, key);
    if (!v || v->type != JsonValue::Type::String) {
        throw std::runtime_error(std::string("manifest.json 缺少字符串字段: ") + key);
    }
    return v->strVal;
}

std::string formatChannelFilename(int oneBasedChannel) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "ir_ch%02d.wav", oneBasedChannel);
    return buf;
}

std::string knownFolderPath(REFKNOWNFOLDERID folderId) {
    PWSTR rawPath = nullptr;
    std::string result;
    if (SUCCEEDED(SHGetKnownFolderPath(folderId, KF_FLAG_DEFAULT, nullptr, &rawPath)) && rawPath != nullptr) {
        result = wideToUtf8(rawPath);
    }
    if (rawPath != nullptr) {
        CoTaskMemFree(rawPath);
    }
    return result;
}

}  // namespace

// ---------------------------------------------------------------------------
// WaveIO
// ---------------------------------------------------------------------------
AudioFileData WaveIO::read(const std::string& path) {
    std::ifstream file(pathFromUtf8(path), std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("无法打开 WAV 文件: " + path);
    }
    const std::streamsize fileSize = file.tellg();
    if (fileSize < 44) {
        throw std::runtime_error("File too small for WAV: " + path);
    }
    file.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(fileSize));
    if (!file.read(reinterpret_cast<char*>(data.data()), fileSize)) {
        throw std::runtime_error("读取 WAV 文件失败: " + path);
    }

    if (std::memcmp(data.data(), "RIFF", 4) != 0 || std::memcmp(data.data() + 8, "WAVE", 4) != 0) {
        throw std::runtime_error("Not a RIFF/WAVE file: " + path);
    }

    size_t cursor = 12;
    bool hasFmt = false;
    WaveFormatInfo formatInfo;
    size_t dataOffset = 0;
    size_t dataSize = 0;

    while (cursor + 8 <= data.size()) {
        const uint8_t* hdr = data.data() + cursor;
        const uint32_t chunkSize = readU32LE(hdr + 4);
        const size_t chunkStart = cursor + 8;
        const size_t chunkEnd = chunkStart + static_cast<size_t>(chunkSize);
        if (chunkEnd > data.size()) {
            throw std::runtime_error("Chunk extends beyond file: " + path);
        }

        if (std::memcmp(hdr, "fmt ", 4) == 0) {
            formatInfo = parseFormatChunk(data.data() + chunkStart, chunkSize);
            hasFmt = true;
        } else if (std::memcmp(hdr, "data", 4) == 0) {
            dataOffset = chunkStart;
            dataSize = chunkSize;
        }

        cursor = chunkEnd + (chunkSize % 2);
    }

    if (!hasFmt || dataSize == 0) {
        throw std::runtime_error("Missing fmt or data chunk: " + path);
    }

    const int bytesPerSample = formatInfo.bytesPerSample();
    const int bytesPerFrame = bytesPerSample * static_cast<int>(formatInfo.channelCount);
    if (bytesPerFrame <= 0 || dataSize % static_cast<size_t>(bytesPerFrame) != 0) {
        throw std::runtime_error("WAV data size is not aligned to the channel/sample format.");
    }

    const size_t frameCount = dataSize / static_cast<size_t>(bytesPerFrame);
    const size_t totalSamples = frameCount * static_cast<size_t>(formatInfo.channelCount);
    std::vector<float> interleaved(totalSamples);
    const uint8_t* ptr = data.data() + dataOffset;

    if (formatInfo.formatCode == 1 && formatInfo.bitsPerSample == 8) {
        for (size_t i = 0; i < totalSamples; ++i) {
            interleaved[i] = (static_cast<float>(ptr[i]) - 128.0f) / 128.0f;
        }
    } else if (formatInfo.formatCode == 1 && formatInfo.bitsPerSample == 16) {
        for (size_t i = 0; i < totalSamples; ++i) {
            const int16_t raw = static_cast<int16_t>(readU16LE(ptr + i * 2));
            interleaved[i] = std::max(-1.0f, static_cast<float>(raw) / 32767.0f);
        }
    } else if (formatInfo.formatCode == 1 && formatInfo.bitsPerSample == 24) {
        for (size_t i = 0; i < totalSamples; ++i) {
            const size_t o = i * 3;
            int32_t value = static_cast<int32_t>(ptr[o]) | (static_cast<int32_t>(ptr[o + 1]) << 8) |
                            (static_cast<int32_t>(ptr[o + 2]) << 16);
            if (value & 0x800000) {
                value |= ~0xFFFFFF;
            }
            interleaved[i] = static_cast<float>(value) / 8388608.0f;
        }
    } else if (formatInfo.formatCode == 1 && formatInfo.bitsPerSample == 32) {
        for (size_t i = 0; i < totalSamples; ++i) {
            const int32_t raw = static_cast<int32_t>(readU32LE(ptr + i * 4));
            interleaved[i] = std::max(-1.0f, static_cast<float>(static_cast<double>(raw) / 2147483648.0));
        }
    } else if (formatInfo.formatCode == 3 && formatInfo.bitsPerSample == 32) {
        for (size_t i = 0; i < totalSamples; ++i) {
            const uint32_t bits = readU32LE(ptr + i * 4);
            float f = 0.0f;
            std::memcpy(&f, &bits, sizeof(f));
            interleaved[i] = f;
        }
    } else if (formatInfo.formatCode == 3 && formatInfo.bitsPerSample == 64) {
        for (size_t i = 0; i < totalSamples; ++i) {
            const uint64_t bits = readU64LE(ptr + i * 8);
            double d = 0.0;
            std::memcpy(&d, &bits, sizeof(d));
            interleaved[i] = static_cast<float>(d);
        }
    } else {
        throw std::runtime_error("Unsupported WAV encoding: formatCode=" + std::to_string(formatInfo.formatCode) +
                                 ", bitsPerSample=" + std::to_string(formatInfo.bitsPerSample) +
                                 ". Supported: PCM8/16/24/32, Float32/64, including WAVE_FORMAT_EXTENSIBLE.");
    }

    AudioFileData result;
    result.sampleRate = static_cast<double>(formatInfo.sampleRate);
    result.channels = deinterleaveSamples(interleaved, static_cast<int>(formatInfo.channelCount));
    return result;
}

void WaveIO::writeFloat32(const std::string& path, double sampleRate, const std::vector<std::vector<float>>& channels) {
    if (channels.empty()) {
        throw std::runtime_error("Channel array is empty.");
    }
    const size_t frameCount = channels.front().size();
    for (const auto& ch : channels) {
        if (ch.size() != frameCount) {
            throw std::runtime_error("Channel lengths do not match.");
        }
    }
    const std::vector<float> interleaved = interleaveChannels(channels);
    writeInterleavedFloat32(path, sampleRate, static_cast<int>(channels.size()), interleaved);
}

void WaveIO::writeInterleavedFloat32(const std::string& path, double sampleRate, int channelCount,
                                     const std::vector<float>& interleavedSamples) {
    if (channelCount <= 0 || sampleRate <= 0.0) {
        throw std::runtime_error("Invalid WAV write parameters.");
    }
    const uint64_t dataBytes64 = static_cast<uint64_t>(interleavedSamples.size()) * 4ULL;
    if (dataBytes64 + 36ULL > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("WAV data exceeds 4 GB RIFF limit.");
    }

    const uint32_t fmtChunkSize = 16;
    const uint16_t bytesPerSample = 4;
    const uint32_t dataChunkSize = static_cast<uint32_t>(dataBytes64);
    const uint32_t riffSize = 4 + (8 + fmtChunkSize) + (8 + dataChunkSize);
    const uint32_t sr = static_cast<uint32_t>(std::llround(sampleRate));
    const uint16_t blockAlign = static_cast<uint16_t>(channelCount * bytesPerSample);
    const uint32_t byteRate = sr * static_cast<uint32_t>(blockAlign);

    std::vector<uint8_t> header;
    header.reserve(44);
    appendAscii(header, "RIFF");
    appendU32LE(header, riffSize);
    appendAscii(header, "WAVE");
    appendAscii(header, "fmt ");
    appendU32LE(header, fmtChunkSize);
    appendU16LE(header, 3);  // IEEE float
    appendU16LE(header, static_cast<uint16_t>(channelCount));
    appendU32LE(header, sr);
    appendU32LE(header, byteRate);
    appendU16LE(header, blockAlign);
    appendU16LE(header, static_cast<uint16_t>(bytesPerSample * 8));
    appendAscii(header, "data");
    appendU32LE(header, dataChunkSize);

    const fs::path target = pathFromUtf8(path);
    std::error_code ec;
    if (target.has_parent_path()) {
        fs::create_directories(target.parent_path(), ec);
    }

    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("无法创建 WAV 输出文件: " + path);
    }
    out.write(reinterpret_cast<const char*>(header.data()), static_cast<std::streamsize>(header.size()));
    if (!interleavedSamples.empty()) {
        // Windows x64 is little-endian IEEE 754, matching float bit pattern directly.
        out.write(reinterpret_cast<const char*>(interleavedSamples.data()), static_cast<std::streamsize>(dataBytes64));
    }
    out.flush();
    if (!out) {
        throw std::runtime_error("写入 WAV 数据失败: " + path);
    }
}

// ---------------------------------------------------------------------------
// Session & IR helpers
// ---------------------------------------------------------------------------
std::vector<float> interleaveChannels(const std::vector<std::vector<float>>& channels) {
    if (channels.empty()) {
        return {};
    }
    const size_t channelCount = channels.size();
    const size_t frameCount = channels.front().size();
    std::vector<float> output(frameCount * channelCount, 0.0f);
    for (size_t frame = 0; frame < frameCount; ++frame) {
        for (size_t ch = 0; ch < channelCount; ++ch) {
            output[frame * channelCount + ch] = channels[ch][frame];
        }
    }
    return output;
}

std::vector<std::vector<float>> deinterleaveSamples(const std::vector<float>& samples, int channels) {
    if (channels <= 0) {
        return {};
    }
    const size_t chCount = static_cast<size_t>(channels);
    const size_t frameCount = samples.size() / chCount;
    std::vector<std::vector<float>> output(chCount, std::vector<float>(frameCount, 0.0f));
    for (size_t frame = 0; frame < frameCount; ++frame) {
        for (size_t ch = 0; ch < chCount; ++ch) {
            output[ch][frame] = samples[frame * chCount + ch];
        }
    }
    return output;
}

std::vector<float> padSamples(const std::vector<float>& samples, int length) {
    if (length <= 0) {
        return {};
    }
    const size_t target = static_cast<size_t>(length);
    if (samples.size() >= target) {
        return std::vector<float>(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(target));
    }
    std::vector<float> out(target, 0.0f);
    std::memcpy(out.data(), samples.data(), samples.size() * sizeof(float));
    return out;
}

MeasurementManifest loadManifestFile(const std::string& sessionDirPath) {
    const fs::path manifestPath = pathFromUtf8(sessionDirPath) / L"manifest.json";
    const std::string jsonText = readTextFileUtf8(pathToUtf8(manifestPath));
    const JsonValue root = JsonParser(jsonText).parse();
    if (root.type != JsonValue::Type::Object) {
        throw std::runtime_error("manifest.json 必须是 JSON 对象。");
    }

    MeasurementManifest m;
    m.channels = requireInt(root, "channels");
    m.sampleRate = requireDouble(root, "sampleRate");
    m.sweepSeconds = requireDouble(root, "sweepSeconds");
    m.leadSilenceSeconds = requireDouble(root, "leadSilenceSeconds");
    m.tailSilenceSeconds = requireDouble(root, "tailSilenceSeconds");
    m.startFrequency = requireDouble(root, "startFrequency");
    m.endFrequency = requireDouble(root, "endFrequency");
    m.irLength = requireInt(root, "irLength");
    m.prePeakSamples = requireInt(root, "prePeakSamples");
    m.stimulusFilename = requireString(root, "stimulusFilename");
    m.recordedFilename = requireString(root, "recordedFilename");

    if (const JsonValue* sl = findField(root, "sweepLevelDB")) {
        if (sl->type == JsonValue::Type::Number) {
            m.sweepLevelDB = sl->numVal;
        } else if (sl->type == JsonValue::Type::Null) {
            m.sweepLevelDB = std::nullopt;
        }
    } else {
        m.sweepLevelDB = std::nullopt;
    }
    return m;
}

void saveManifestFile(const std::string& sessionDirPath, const MeasurementManifest& manifest) {
    JsonValue root;
    root.type = JsonValue::Type::Object;

    auto setNum = [&](const char* key, double val) {
        JsonValue n;
        n.type = JsonValue::Type::Number;
        n.numVal = val;
        root.objVal[key] = std::move(n);
    };
    auto setStr = [&](const char* key, const std::string& val) {
        JsonValue s;
        s.type = JsonValue::Type::String;
        s.strVal = val;
        root.objVal[key] = std::move(s);
    };

    setNum("channels", manifest.channels);
    setNum("sampleRate", manifest.sampleRate);
    setNum("sweepSeconds", manifest.sweepSeconds);
    setNum("leadSilenceSeconds", manifest.leadSilenceSeconds);
    setNum("tailSilenceSeconds", manifest.tailSilenceSeconds);
    setNum("startFrequency", manifest.startFrequency);
    setNum("endFrequency", manifest.endFrequency);
    setNum("irLength", manifest.irLength);
    setNum("prePeakSamples", manifest.prePeakSamples);
    if (manifest.sweepLevelDB.has_value()) {
        setNum("sweepLevelDB", *manifest.sweepLevelDB);
    }
    setStr("stimulusFilename", manifest.stimulusFilename);
    setStr("recordedFilename", manifest.recordedFilename);

    const fs::path manifestPath = pathFromUtf8(sessionDirPath) / L"manifest.json";
    writeTextFileAtomic(pathToUtf8(manifestPath), serializeJson(root) + "\n");
}

std::vector<SessionInfo> scanSessionLibrary(const std::string& libraryDirPath) {
    const fs::path root = pathFromUtf8(libraryDirPath);
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        return {};
    }

    std::vector<fs::path> dirs;
    for (const auto& entry : fs::directory_iterator(root, fs::directory_options::skip_permission_denied, ec)) {
        if (entry.is_directory(ec)) {
            const std::wstring name = entry.path().filename().wstring();
            if (!name.empty() && name[0] != L'.') {
                dirs.push_back(entry.path());
            }
        }
    }
    std::sort(dirs.begin(), dirs.end(), [](const fs::path& a, const fs::path& b) {
        return a.filename().wstring() < b.filename().wstring();
    });

    std::vector<SessionInfo> sessions;
    for (const auto& dir : dirs) {
        const fs::path manifestPath = dir / L"manifest.json";
        const fs::path irDir = dir / L"ir";
        if (!fs::exists(manifestPath, ec) || !fs::exists(irDir, ec)) {
            continue;
        }
        try {
            SessionInfo info;
            info.path = pathToUtf8(dir);
            info.name = pathToUtf8(dir.filename());
            info.manifest = loadManifestFile(info.path);
            sessions.push_back(std::move(info));
        } catch (...) {
            // Skip unreadable or malformed session folders.
        }
    }
    return sessions;
}

std::vector<StereoIR> loadIRBankFiles(const std::string& sessionDirPath, int channels, double* outSampleRate) {
    if (channels <= 0) {
        throw std::runtime_error("通道数必须大于 0。");
    }
    const fs::path irDir = pathFromUtf8(sessionDirPath) / L"ir";
    std::vector<StereoIR> result;
    result.reserve(static_cast<size_t>(channels));
    double expectedRate = -1.0;

    for (int index = 0; index < channels; ++index) {
        const std::string filename = formatChannelFilename(index + 1);
        const fs::path filePath = irDir / utf8ToWide(filename);
        const AudioFileData ir = WaveIO::read(pathToUtf8(filePath));
        if (ir.channelCount() < 2) {
            throw std::runtime_error("IR 文件不是双声道: " + filename);
        }
        if (expectedRate < 0.0) {
            expectedRate = ir.sampleRate;
        } else if (std::abs(expectedRate - ir.sampleRate) > 1.0) {
            throw std::runtime_error("IR 文件采样率不一致: " + filename);
        }
        result.push_back({ir.channels[0], ir.channels[1]});
    }
    if (outSampleRate != nullptr && expectedRate > 0.0) {
        *outSampleRate = expectedRate;
    }
    return result;
}

IRBankForRendering prepareIRBankForRendering(const std::vector<StereoIR>& rawIRs) {
    float originalPeak = 0.0f;
    for (const auto& ir : rawIRs) {
        originalPeak = std::max(originalPeak, DSP::peakMagnitude(ir.left));
        originalPeak = std::max(originalPeak, DSP::peakMagnitude(ir.right));
    }

    constexpr float kSafePeak = 0.25f;
    const float scale = originalPeak > kSafePeak ? (kSafePeak / originalPeak) : 1.0f;
    if (scale >= 1.0f) {
        return {rawIRs, originalPeak, 1.0f};
    }

    std::vector<StereoIR> scaled;
    scaled.reserve(rawIRs.size());
    for (const auto& ir : rawIRs) {
        StereoIR s;
        s.left.resize(ir.left.size());
        s.right.resize(ir.right.size());
        for (size_t i = 0; i < ir.left.size(); ++i) s.left[i] = ir.left[i] * scale;
        for (size_t i = 0; i < ir.right.size(); ++i) s.right[i] = ir.right[i] * scale;
        scaled.push_back(std::move(s));
    }
    return {std::move(scaled), originalPeak, scale};
}

IRBankForRendering loadIRBankForRendering(const std::string& sessionDirPath, int channels, double* outSampleRate) {
    return prepareIRBankForRendering(loadIRBankFiles(sessionDirPath, channels, outSampleRate));
}

RenderIRSelection loadBuiltInIRBankForRendering(BuiltInIRPreset preset, int channels,
                                                const std::string& resourceRootOverride) {
    const std::wstring presetFolder = utf8ToWide(folderName(preset));
    std::vector<fs::path> candidates;

    if (!resourceRootOverride.empty()) {
        const fs::path root = pathFromUtf8(resourceRootOverride);
        candidates.push_back(root / L"BuiltInIR" / presetFolder);
        candidates.push_back(root / presetFolder);
    }

    const fs::path exeDir = pathFromUtf8(executableDirectory());
    candidates.push_back(exeDir / L"Resources" / L"BuiltInIR" / presetFolder);
    candidates.push_back(exeDir / L"BuiltInIR" / presetFolder);
    candidates.push_back(exeDir.parent_path() / L"Resources" / L"BuiltInIR" / presetFolder);

    fs::path ancestor = exeDir;
    for (int level = 0; level < 5 && !ancestor.empty(); ++level) {
        candidates.push_back(ancestor / L"Sources" / L"Resources" / L"BuiltInIR" / presetFolder);
        if (ancestor == ancestor.parent_path()) break;
        ancestor = ancestor.parent_path();
    }

    std::error_code ec;
    fs::path foundDir;
    for (const auto& dir : candidates) {
        if (fs::exists(dir / L"ir_ch01.wav", ec)) {
            foundDir = dir;
            break;
        }
    }

    if (foundDir.empty()) {
        throw std::runtime_error(displayName(preset) + " 尚未安装。请放入 Resources/BuiltInIR/" +
                                 folderName(preset) + "/ir_ch01.wav ... ir_ch16.wav。");
    }

    std::vector<StereoIR> rawIRs;
    rawIRs.reserve(static_cast<size_t>(channels));
    double sampleRate = -1.0;

    for (int index = 0; index < channels; ++index) {
        const std::string filename = formatChannelFilename(index + 1);
        const fs::path filePath = foundDir / utf8ToWide(filename);
        if (!fs::exists(filePath, ec)) {
            throw std::runtime_error(displayName(preset) + " 尚未安装完整。缺少 " + filename + "。");
        }
        const AudioFileData ir = WaveIO::read(pathToUtf8(filePath));
        if (ir.channelCount() < 2) {
            throw std::runtime_error("内置 IR 文件不是双声道: " + filename);
        }
        if (sampleRate > 0.0 && std::abs(sampleRate - ir.sampleRate) > 1.0) {
            throw std::runtime_error("内置 IR 采样率不一致: " + filename);
        }
        sampleRate = ir.sampleRate;
        rawIRs.push_back({ir.channels[0], ir.channels[1]});
    }

    RenderIRSelection selection;
    selection.name = displayName(preset);
    selection.channels = static_cast<int>(rawIRs.size());
    selection.sampleRate = sampleRate > 0.0 ? sampleRate : 48000.0;
    selection.irBank = prepareIRBankForRendering(rawIRs);
    return selection;
}

ExtractionResult extractIRsToDisk(const std::string& sessionDirPath, const MeasurementManifest& manifest,
                                  const AudioFileData& recorded, std::function<void(double)> progress) {
    if (recorded.channelCount() < 2) {
        throw std::runtime_error("录音必须至少为双声道。");
    }
    if (recorded.frameCount() <= 0) {
        throw std::runtime_error("录音数据为空。");
    }
    if (std::abs(recorded.sampleRate - manifest.sampleRate) > 1.0) {
        throw std::runtime_error("录音采样率与会话配置不一致。");
    }
    if (manifest.channels <= 0 || manifest.irLength <= 0) {
        throw std::runtime_error("会话通道数或 IR 长度无效。");
    }

    // Detect clipping on recorded stereo channels before deconvolution/scaling.
    float recordingPeak = 0.0f;
    for (int ch = 0; ch < 2; ++ch) {
        recordingPeak = std::max(recordingPeak, DSP::peakMagnitude(recorded.channels[static_cast<size_t>(ch)]));
    }
    const bool recordingClipped = recordingPeak >= 0.999f;

    const std::vector<float> rawSweep =
        DSP::makeLogSweep(manifest.sampleRate, manifest.sweepSeconds, manifest.startFrequency, manifest.endFrequency);
    const float linearGain = manifest.resolvedSweepLinearGain();
    std::vector<float> sweep(rawSweep.size());
    for (size_t i = 0; i < rawSweep.size(); ++i) {
        sweep[i] = rawSweep[i] * linearGain;
    }
    const std::vector<float> inverseSweep =
        DSP::makeInverseSweep(sweep, manifest.sampleRate, manifest.startFrequency, manifest.endFrequency);

    const fs::path irDir = pathFromUtf8(sessionDirPath) / L"ir";
    std::error_code ec;
    fs::create_directories(irDir, ec);
    if (ec) {
        throw std::runtime_error("无法创建 IR 目录: " + pathToUtf8(irDir));
    }

    struct FullExtractedIR {
        std::vector<float> left;
        std::vector<float> right;
        int peakIndex = 0;
    };
    std::vector<FullExtractedIR> extractedFullIRs;
    extractedFullIRs.reserve(static_cast<size_t>(manifest.channels));

    const int recordedFrames = recorded.frameCount();
    const int sectionFrames = manifest.sectionFrames();
    const int leadFrames = manifest.leadFrames();
    const int sweepFrames = manifest.sweepFrames();
    const int tailFrames = manifest.tailFrames();

    for (int ch = 0; ch < manifest.channels; ++ch) {
        const int expectedStart = ch * sectionFrames + leadFrames;
        const int captureStart = std::max(0, expectedStart - manifest.prePeakSamples);
        const int captureEnd = std::min(recordedFrames, expectedStart + sweepFrames + tailFrames + manifest.prePeakSamples);
        if (captureEnd <= captureStart) {
            throw std::runtime_error("录音长度不足，无法覆盖第 " + std::to_string(ch + 1) + " 声道测试段落。");
        }

        std::vector<float> leftSeg(recorded.channels[0].begin() + captureStart, recorded.channels[0].begin() + captureEnd);
        std::vector<float> rightSeg(recorded.channels[1].begin() + captureStart, recorded.channels[1].begin() + captureEnd);

        std::vector<float> irLeftFull = DSP::convolve(leftSeg, inverseSweep);
        std::vector<float> irRightFull = DSP::convolve(rightSeg, inverseSweep);

        const int searchStart = std::max(0, static_cast<int>(sweep.size()) - 1);
        const int searchEnd = std::min(static_cast<int>(irLeftFull.size()),
                                       searchStart + manifest.prePeakSamples + tailFrames + 2048);
        const int peakIndex = DSP::argMaxMagnitude(irLeftFull, irRightFull, searchStart, searchEnd);

        extractedFullIRs.push_back({std::move(irLeftFull), std::move(irRightFull), peakIndex});
        if (progress) {
            progress(static_cast<double>(ch + 1) / static_cast<double>(manifest.channels) * 0.75);
        }
    }

    int earliestPeakIndex = extractedFullIRs.front().peakIndex;
    for (const auto& item : extractedFullIRs) {
        earliestPeakIndex = std::min(earliestPeakIndex, item.peakIndex);
    }
    const int commonIRStart = std::max(0, earliestPeakIndex - manifest.prePeakSamples);

    std::vector<StereoIR> croppedIRs;
    croppedIRs.reserve(extractedFullIRs.size());
    float globalPeak = 0.0f;

    for (const auto& fullIR : extractedFullIRs) {
        const int maxAvailable = static_cast<int>(std::min(fullIR.left.size(), fullIR.right.size()));
        const int sliceStart = std::min(commonIRStart, maxAvailable);
        const int sliceEnd = std::min(maxAvailable, sliceStart + manifest.irLength);

        std::vector<float> leftSlice(fullIR.left.begin() + sliceStart, fullIR.left.begin() + sliceEnd);
        std::vector<float> rightSlice(fullIR.right.begin() + sliceStart, fullIR.right.begin() + sliceEnd);
        std::vector<float> leftIR = padSamples(leftSlice, manifest.irLength);
        std::vector<float> rightIR = padSamples(rightSlice, manifest.irLength);

        globalPeak = std::max(globalPeak, DSP::peakMagnitude(leftIR));
        globalPeak = std::max(globalPeak, DSP::peakMagnitude(rightIR));
        croppedIRs.push_back({std::move(leftIR), std::move(rightIR)});
    }

    constexpr float kIRWritePeak = 0.25f;
    const float irScale = globalPeak > kIRWritePeak ? (kIRWritePeak / globalPeak) : 1.0f;

    for (size_t ch = 0; ch < croppedIRs.size(); ++ch) {
        std::vector<float> leftOut = croppedIRs[ch].left;
        std::vector<float> rightOut = croppedIRs[ch].right;
        if (irScale < 1.0f) {
            for (float& s : leftOut) s *= irScale;
            for (float& s : rightOut) s *= irScale;
        }
        const fs::path outPath = irDir / utf8ToWide(formatChannelFilename(static_cast<int>(ch + 1)));
        WaveIO::writeFloat32(pathToUtf8(outPath), recorded.sampleRate, {leftOut, rightOut});
        if (progress) {
            progress(0.75 + static_cast<double>(ch + 1) / static_cast<double>(croppedIRs.size()) * 0.25);
        }
    }

    ExtractionResult result;
    result.recordingClipped = recordingClipped;
    result.recordingPeak = recordingPeak;
    result.extractedGlobalPeak = globalPeak;
    result.appliedScale = irScale;
    result.commonIRStart = commonIRStart;
    return result;
}

void writeMeasurementSessionFiles(const std::string& sessionDirPath, const MeasurementManifest& manifest,
                                  std::function<void(double)> progress) {
    if (manifest.channels <= 0 || manifest.sampleRate <= 0.0 || manifest.sweepSeconds <= 0.0 ||
        manifest.irLength <= 0) {
        throw std::runtime_error("测量参数无效。");
    }

    const fs::path sessionDir = pathFromUtf8(sessionDirPath);
    std::error_code ec;
    fs::create_directories(sessionDir, ec);
    if (ec) {
        throw std::runtime_error("无法创建测量会话目录: " + sessionDirPath);
    }

    const std::vector<float> rawSweep =
        DSP::makeLogSweep(manifest.sampleRate, manifest.sweepSeconds, manifest.startFrequency, manifest.endFrequency);
    const float linearGain = manifest.resolvedSweepLinearGain();
    std::vector<float> sweep(rawSweep.size());
    for (size_t i = 0; i < rawSweep.size(); ++i) {
        sweep[i] = rawSweep[i] * linearGain;
    }
    if (progress) progress(0.15);

    const int sectionFrames = manifest.sectionFrames();
    const int leadFrames = manifest.leadFrames();
    const size_t timelineFrames = static_cast<size_t>(sectionFrames) * static_cast<size_t>(manifest.channels);
    std::vector<float> interleaved(timelineFrames * static_cast<size_t>(manifest.channels), 0.0f);

    for (int ch = 0; ch < manifest.channels; ++ch) {
        const size_t startFrame = static_cast<size_t>(ch) * static_cast<size_t>(sectionFrames) + static_cast<size_t>(leadFrames);
        for (size_t i = 0; i < sweep.size(); ++i) {
            const size_t frame = startFrame + i;
            if (frame < timelineFrames) {
                interleaved[frame * static_cast<size_t>(manifest.channels) + static_cast<size_t>(ch)] = sweep[i];
            }
        }
    }
    if (progress) progress(0.75);

    WaveIO::writeInterleavedFloat32(pathToUtf8(sessionDir / utf8ToWide(manifest.stimulusFilename)),
                                    manifest.sampleRate, manifest.channels, interleaved);
    WaveIO::writeFloat32(pathToUtf8(sessionDir / L"reference_sweep.wav"), manifest.sampleRate, {sweep});
    saveManifestFile(sessionDirPath, manifest);
    if (progress) progress(1.0);
}

// ---------------------------------------------------------------------------
// App Settings
// ---------------------------------------------------------------------------
std::string defaultSessionLibraryDirectory() {
    std::string base = knownFolderPath(FOLDERID_Music);
    if (base.empty()) base = knownFolderPath(FOLDERID_Documents);
    if (base.empty()) base = knownFolderPath(FOLDERID_Profile);
    if (base.empty()) base = executableDirectory();
    return pathToUtf8(pathFromUtf8(base) / L"16ch IR Renderer" / L"Sessions");
}

std::string defaultSettingsFilePath() {
    std::string base = knownFolderPath(FOLDERID_RoamingAppData);
    if (base.empty()) base = executableDirectory();
    return pathToUtf8(pathFromUtf8(base) / L"16ch IR Renderer" / L"settings.json");
}

AppSettings loadAppSettings(const std::string& path) {
    AppSettings settings;
    const std::string resolvedPath = path.empty() ? defaultSettingsFilePath() : path;
    try {
        std::error_code ec;
        if (!fs::exists(pathFromUtf8(resolvedPath), ec)) {
            settings.sessionLibraryDirectory = defaultSessionLibraryDirectory();
            return settings;
        }
        const std::string text = readTextFileUtf8(resolvedPath);
        const JsonValue root = JsonParser(text).parse();
        if (root.type != JsonValue::Type::Object) {
            settings.sessionLibraryDirectory = defaultSessionLibraryDirectory();
            return settings;
        }

        auto getStr = [&](const char* key, std::string& target) {
            if (const JsonValue* v = findField(root, key); v && v->type == JsonValue::Type::String) {
                target = v->strVal;
            }
        };
        auto getBool = [&](const char* key, bool& target) {
            if (const JsonValue* v = findField(root, key); v && v->type == JsonValue::Type::Bool) {
                target = v->boolVal;
            }
        };
        auto getInt = [&](const char* key, int& target) {
            if (const JsonValue* v = findField(root, key); v && v->type == JsonValue::Type::Number) {
                target = static_cast<int>(std::llround(v->numVal));
            }
        };
        auto getDouble = [&](const char* key, double& target) {
            if (const JsonValue* v = findField(root, key); v && v->type == JsonValue::Type::Number) {
                target = v->numVal;
            }
        };

        getStr("sessionLibraryDirectory", settings.sessionLibraryDirectory);
        getStr("selectedSessionID", settings.selectedSessionID);
        getStr("realtimeInputUID", settings.realtimeInputUID);
        getStr("realtimeOutputUID", settings.realtimeOutputUID);
        getStr("measurementInputUID", settings.measurementInputUID);
        getStr("measurementOutputUID", settings.measurementOutputUID);
        getStr("selectedIRSourceRaw", settings.selectedIRSourceRaw);
        getBool("headTrackingEnabled", settings.headTrackingEnabled);
        getBool("headTrackingOSCEnabled", settings.headTrackingOSCEnabled);
        getInt("headTrackingOSCPort", settings.headTrackingOSCPort);
        if (settings.headTrackingOSCPort < 1 || settings.headTrackingOSCPort > 65535) {
            settings.headTrackingOSCPort = 8000;
        }
        getInt("realtimeBlockSize", settings.realtimeBlockSize);
        getDouble("realtimeOutputTrimDB", settings.realtimeOutputTrimDB);
        getInt("realtimePrefillBlocks", settings.realtimePrefillBlocks);
        getDouble("sweepLevelDB", settings.sweepLevelDB);
        getInt("irLength", settings.irLength);
        getInt("prePeakSamples", settings.prePeakSamples);

        if (const JsonValue* groups = findField(root, "monitorSoloGroups");
            groups && groups->type == JsonValue::Type::Array && groups->arrVal.size() == 3) {
            std::vector<std::vector<bool>> parsed(3, std::vector<bool>(16, false));
            bool ok = true;
            for (size_t g = 0; g < 3; ++g) {
                if (groups->arrVal[g].type != JsonValue::Type::Array || groups->arrVal[g].arrVal.size() != 16) {
                    ok = false;
                    break;
                }
                for (size_t ch = 0; ch < 16; ++ch) {
                    if (groups->arrVal[g].arrVal[ch].type != JsonValue::Type::Bool) {
                        ok = false;
                        break;
                    }
                    parsed[g][ch] = groups->arrVal[g].arrVal[ch].boolVal;
                }
            }
            if (ok) {
                settings.monitorSoloGroups = std::move(parsed);
            }
        }
    } catch (...) {
        settings = AppSettings{};
    }
    if (settings.sessionLibraryDirectory.empty()) {
        settings.sessionLibraryDirectory = defaultSessionLibraryDirectory();
    }
    return settings;
}

void saveAppSettings(const AppSettings& settings, const std::string& path) {
    const std::string resolvedPath = path.empty() ? defaultSettingsFilePath() : path;
    JsonValue root;
    root.type = JsonValue::Type::Object;

    auto setStr = [&](const char* key, const std::string& val) {
        JsonValue v;
        v.type = JsonValue::Type::String;
        v.strVal = val;
        root.objVal[key] = std::move(v);
    };
    auto setBool = [&](const char* key, bool val) {
        JsonValue v;
        v.type = JsonValue::Type::Bool;
        v.boolVal = val;
        root.objVal[key] = std::move(v);
    };
    auto setNum = [&](const char* key, double val) {
        JsonValue v;
        v.type = JsonValue::Type::Number;
        v.numVal = val;
        root.objVal[key] = std::move(v);
    };

    setStr("sessionLibraryDirectory", settings.sessionLibraryDirectory);
    setStr("selectedSessionID", settings.selectedSessionID);
    setStr("realtimeInputUID", settings.realtimeInputUID);
    setStr("realtimeOutputUID", settings.realtimeOutputUID);
    setStr("measurementInputUID", settings.measurementInputUID);
    setStr("measurementOutputUID", settings.measurementOutputUID);
    setStr("selectedIRSourceRaw", settings.selectedIRSourceRaw);
    setBool("headTrackingEnabled", settings.headTrackingEnabled);
    setBool("headTrackingOSCEnabled", settings.headTrackingOSCEnabled);
    setNum("headTrackingOSCPort", settings.headTrackingOSCPort);
    setNum("realtimeBlockSize", settings.realtimeBlockSize);
    setNum("realtimeOutputTrimDB", settings.realtimeOutputTrimDB);
    setNum("realtimePrefillBlocks", settings.realtimePrefillBlocks);
    setNum("sweepLevelDB", settings.sweepLevelDB);
    setNum("irLength", settings.irLength);
    setNum("prePeakSamples", settings.prePeakSamples);

    JsonValue groupsArr;
    groupsArr.type = JsonValue::Type::Array;
    for (size_t g = 0; g < 3; ++g) {
        JsonValue row;
        row.type = JsonValue::Type::Array;
        for (size_t ch = 0; ch < 16; ++ch) {
            JsonValue b;
            b.type = JsonValue::Type::Bool;
            b.boolVal = (g < settings.monitorSoloGroups.size() && ch < settings.monitorSoloGroups[g].size())
                            ? settings.monitorSoloGroups[g][ch]
                            : false;
            row.arrVal.push_back(std::move(b));
        }
        groupsArr.arrVal.push_back(std::move(row));
    }
    root.objVal["monitorSoloGroups"] = std::move(groupsArr);

    writeTextFileAtomic(resolvedPath, serializeJson(root) + "\n");
}

}  // namespace ir16
