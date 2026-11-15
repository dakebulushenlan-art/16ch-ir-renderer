// OscReceiver.h - Winsock2 UDP OSC head-tracker receiver (replaces HeadTrackerOSC.swift).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace ir16 {

struct HeadTrackerPose {
    std::optional<double> yaw;
    std::optional<double> pitch;
    std::optional<double> roll;
    std::string address;
    std::string debugSummary;
};

class HeadTrackerOSCReceiver {
public:
    using Handler = std::function<void(const HeadTrackerPose&)>;

    HeadTrackerOSCReceiver(uint16_t port = 8000, Handler handler = nullptr);
    ~HeadTrackerOSCReceiver();

    HeadTrackerOSCReceiver(const HeadTrackerOSCReceiver&) = delete;
    HeadTrackerOSCReceiver& operator=(const HeadTrackerOSCReceiver&) = delete;

    // Binds UDP 0.0.0.0:port and starts the receive thread.
    // Throws std::runtime_error if Winsock init or bind fails. Restarts if already running.
    void start();
    // Stops and joins the receive thread (returns within ~100 ms). Safe to call repeatedly.
    void stop();
    bool isRunning() const;

    // Parses one big-endian OSC message ("/addr\0\0\0 ,fff\0 ..." with f/i/d args).
    //  - >= 3 values -> yaw, pitch, roll (degrees)
    //  - 1-2 values  -> address containing "yaw" => yaw, "roll" => roll, otherwise pitch (first value)
    // Returns nullopt for malformed packets, unsupported type tags, no values or non-finite values.
    static std::optional<HeadTrackerPose> parsePose(const uint8_t* data, size_t length);

private:
    struct Impl;
    uint16_t port_;
    Handler handler_;
    std::unique_ptr<Impl> impl_;
};

} // namespace ir16
