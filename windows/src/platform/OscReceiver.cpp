// OscReceiver.cpp - Winsock2 UDP OSC head-tracker receiver.
#include "OscReceiver.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace ir16 {

namespace {

uint32_t readU32BE(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

uint64_t readU64BE(const uint8_t* p) {
    return (uint64_t(readU32BE(p)) << 32) | uint64_t(readU32BE(p + 4));
}

// OSC string: bytes up to NUL, then padded with NULs to a 4-byte boundary (NUL terminator is mandatory).
bool readPaddedString(const uint8_t* data, size_t length, size_t& offset, std::string& out) {
    if (offset >= length) return false;
    size_t end = offset;
    while (end < length && data[end] != 0) ++end;
    if (end >= length) return false; // no terminator
    out.assign(reinterpret_cast<const char*>(data + offset), end - offset);
    offset = end + 1;
    while (offset % 4 != 0) ++offset;
    return offset <= length;
}

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    }
    return s;
}

std::optional<HeadTrackerPose> parseMessage(const uint8_t* data, size_t length) {
    size_t offset = 0;
    std::string address, typeTags;
    if (!readPaddedString(data, length, offset, address)) return std::nullopt;
    if (!readPaddedString(data, length, offset, typeTags)) return std::nullopt;
    if (typeTags.empty() || typeTags[0] != ',') return std::nullopt;

    std::vector<double> values;
    for (size_t i = 1; i < typeTags.size(); ++i) {
        switch (typeTags[i]) {
        case 'f': {
            if (offset + 4 > length) return std::nullopt;
            uint32_t bits = readU32BE(data + offset);
            float f;
            std::memcpy(&f, &bits, sizeof(f));
            values.push_back(double(f));
            offset += 4;
            break;
        }
        case 'i': {
            if (offset + 4 > length) return std::nullopt;
            int32_t v = int32_t(readU32BE(data + offset));
            values.push_back(double(v));
            offset += 4;
            break;
        }
        case 'd': {
            if (offset + 8 > length) return std::nullopt;
            uint64_t bits = readU64BE(data + offset);
            double d;
            std::memcpy(&d, &bits, sizeof(d));
            values.push_back(d);
            offset += 8;
            break;
        }
        default:
            return std::nullopt;
        }
    }
    if (values.empty()) return std::nullopt;

    HeadTrackerPose pose;
    pose.address = address;
    std::string summary = address + " " + typeTags + " ";
    for (size_t i = 0; i < values.size(); ++i) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.3f", values[i]);
        if (i) summary += ", ";
        summary += buf;
    }
    pose.debugSummary = std::move(summary);

    const std::string lower = lowerAscii(address);
    if (values.size() >= 3) {
        if (!std::isfinite(values[0]) || !std::isfinite(values[1]) || !std::isfinite(values[2])) return std::nullopt;
        pose.yaw = values[0];
        pose.pitch = values[1];
        pose.roll = values[2];
    } else {
        if (!std::isfinite(values[0])) return std::nullopt;
        if (lower.find("yaw") != std::string::npos) {
            pose.yaw = values[0];
        } else if (lower.find("roll") != std::string::npos) {
            pose.roll = values[0];
        } else {
            pose.pitch = values[0];
        }
    }
    return pose;
}

// Handles "#bundle" packets: returns the first element that parses as a pose.
std::optional<HeadTrackerPose> parsePacket(const uint8_t* data, size_t length, int depth) {
    if (length >= 16 && std::memcmp(data, "#bundle\0", 8) == 0) {
        if (depth > 4) return std::nullopt;
        size_t offset = 16; // skip "#bundle\0" + 8-byte timetag
        while (offset + 4 <= length) {
            uint32_t size = readU32BE(data + offset);
            offset += 4;
            if (size == 0 || offset + size > length) return std::nullopt;
            if (auto pose = parsePacket(data + offset, size, depth + 1)) return pose;
            offset += size;
        }
        return std::nullopt;
    }
    return parseMessage(data, length);
}

} // namespace

struct HeadTrackerOSCReceiver::Impl {
    SOCKET sock = INVALID_SOCKET;
    std::thread thread;
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> running{false};
    bool wsaStarted = false;
    std::mutex lifecycle;
};

HeadTrackerOSCReceiver::HeadTrackerOSCReceiver(uint16_t port, Handler handler)
    : port_(port), handler_(std::move(handler)), impl_(new Impl()) {}

HeadTrackerOSCReceiver::~HeadTrackerOSCReceiver() {
    stop();
}

std::optional<HeadTrackerPose> HeadTrackerOSCReceiver::parsePose(const uint8_t* data, size_t length) {
    if (data == nullptr || length < 4) return std::nullopt;
    return parsePacket(data, length, 0);
}

bool HeadTrackerOSCReceiver::isRunning() const {
    return impl_->running.load();
}

void HeadTrackerOSCReceiver::start() {
    stop();
    std::lock_guard<std::mutex> guard(impl_->lifecycle);

    WSADATA wsa{};
    int rc = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (rc != 0) {
        throw std::runtime_error("Winsock 初始化失败 (WSAStartup " + std::to_string(rc) + ")。");
    }
    impl_->wsaStarted = true;

    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        int err = WSAGetLastError();
        WSACleanup();
        impl_->wsaStarted = false;
        throw std::runtime_error("无法创建 UDP 套接字 (WSA 错误 " + std::to_string(err) + ")。");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port_);
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        int err = WSAGetLastError();
        ::closesocket(s);
        WSACleanup();
        impl_->wsaStarted = false;
        throw std::runtime_error("无法绑定 UDP 端口 " + std::to_string(port_) + " (WSA 错误 " + std::to_string(err) +
                                 (err == WSAEADDRINUSE ? "，端口已被占用" : "") + ")。");
    }

    int rcvbuf = 1 << 16;
    ::setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

    impl_->sock = s;
    impl_->stopRequested = false;
    impl_->running = true;

    Impl* impl = impl_.get();
    Handler handler = handler_;
    impl_->thread = std::thread([impl, s, handler]() {
        std::vector<uint8_t> buffer(8192);
        while (!impl->stopRequested.load()) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(s, &readSet);
            timeval timeout{};
            timeout.tv_sec = 0;
            timeout.tv_usec = 50 * 1000;
            int ready = ::select(0, &readSet, nullptr, nullptr, &timeout);
            if (ready == SOCKET_ERROR) {
                break;
            }
            if (ready == 0) continue;
            // Drain everything queued so a burst of packets cannot build up latency.
            for (int i = 0; i < 64 && !impl->stopRequested.load(); ++i) {
                sockaddr_in from{};
                int fromLen = sizeof(from);
                int n = ::recvfrom(s, reinterpret_cast<char*>(buffer.data()), int(buffer.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &fromLen);
                if (n == SOCKET_ERROR) {
                    int err = WSAGetLastError();
                    if (err == WSAEWOULDBLOCK) break;
                    if (err == WSAECONNRESET) continue; // ICMP port-unreachable from a previous send
                    break;
                }
                if (n <= 0) break;
                if (auto pose = HeadTrackerOSCReceiver::parsePose(buffer.data(), size_t(n))) {
                    if (handler) handler(*pose);
                }
                // Check whether more data is waiting without blocking.
                fd_set again;
                FD_ZERO(&again);
                FD_SET(s, &again);
                timeval zero{};
                if (::select(0, &again, nullptr, nullptr, &zero) <= 0) break;
            }
        }
        impl->running = false;
    });
}

void HeadTrackerOSCReceiver::stop() {
    std::lock_guard<std::mutex> guard(impl_->lifecycle);
    impl_->stopRequested = true;
    if (impl_->thread.joinable()) {
        if (impl_->thread.get_id() == std::this_thread::get_id()) {
            impl_->thread.detach(); // stop() called from the handler itself: cannot join
        } else {
            impl_->thread.join();
        }
    }
    if (impl_->sock != INVALID_SOCKET) {
        ::closesocket(impl_->sock);
        impl_->sock = INVALID_SOCKET;
    }
    if (impl_->wsaStarted) {
        WSACleanup();
        impl_->wsaStarted = false;
    }
    impl_->running = false;
}

} // namespace ir16
