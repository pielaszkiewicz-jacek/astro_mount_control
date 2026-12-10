// CANopen/CiA 402 HAL — NiMotion STMP42SXI over SocketCAN.

#ifndef __linux__
#error "CanOpenHAL requires Linux (SocketCAN)."
#endif

#include "hal/canopen_hal/canopen_hal.h"
#include "hal/sensor_interface.h"
#include "logging/logger.h"
#include "utils/realtime.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>

namespace astro_mount {
namespace hal {

using controllers::CanOpenStatus;

namespace {

uint32_t degPerSecToCounts(double deg_s, double counts_per_degree) {
    const double v = std::abs(deg_s) * counts_per_degree;
    if (v < 1.0) return 1;
    return static_cast<uint32_t>(v);
}

// Human-readable decode of the CiA 402 status-word bits set in a drive fault.
// Bit 8 (0x100) is manufacturer-specific on the STMP42SXI (internal limit).
std::string statusWordBits(uint16_t sw) {
    struct Bit { uint16_t mask; const char* name; };
    static const Bit kBITS[] = {
        {0x0001, "ready"}, {0x0002, "switched-on"}, {0x0004, "op-enabled"},
        {0x0008, "FAULT"}, {0x0010, "voltage"}, {0x0020, "quick-stop"},
        {0x0040, "switch-off-disabled"}, {0x0080, "warning"},
        {0x0100, "bit8-limit"}, {0x0200, "remote"}, {0x0400, "target-reached"},
        {0x0800, "bit11"}, {0x1000, "bit12"}, {0x2000, "bit13"},
        {0x4000, "bit14"}, {0x8000, "bit15"},
    };
    std::ostringstream os;
    bool first = true;
    for (const auto& b : kBITS) {
        if (sw & b.mask) {
            if (!first) os << '|';
            os << b.name;
            first = false;
        }
    }
    return first ? "none" : os.str();
}

} // namespace

// ── CanOpenMotor ───────────────────────────────────────────────────────────

CanOpenHAL::CanOpenMotor::CanOpenMotor(int axis_id, uint8_t can_node_id, CanOpenHAL* parent)
    : axis_id_(axis_id), can_node_id_(can_node_id), parent_(parent),
      start_time_(std::chrono::steady_clock::now()) {}

CanOpenHAL::CanOpenMotor::~CanOpenMotor() = default;

bool CanOpenHAL::CanOpenMotor::enable() {
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const bool ok = iface->enableDrive(static_cast<uint8_t>(axis_id_));
    enabled_ = ok;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::reenable() {
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const bool ok = iface->reenableDrive(static_cast<uint8_t>(axis_id_));
    if (ok) enabled_ = true;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::disable() {
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const bool ok = iface->disableDrive(static_cast<uint8_t>(axis_id_));
    if (ok) enabled_ = false;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::isEnabled() const { return enabled_; }

bool CanOpenHAL::CanOpenMotor::setPosition(double position_deg, double velocity_deg_s,
                                           double acceleration_deg_s2) {
    applySpeedBasedPid(velocity_deg_s);
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const double cpd = config_.encoder_counts_per_degree;
    const int32_t target = static_cast<int32_t>(position_deg * cpd);
    const uint32_t vel = degPerSecToCounts(velocity_deg_s, cpd);
    const uint32_t accel = degPerSecToCounts(acceleration_deg_s2, cpd);
    const bool ok = iface->setPositionTargetPdo(static_cast<uint8_t>(axis_id_),
                                                target, vel, accel);
    if (ok) moving_ = true;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::setPositionRelative(double position_deg, double velocity_deg_s,
                                                   double acceleration_deg_s2) {
    applySpeedBasedPid(velocity_deg_s);
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const double cpd = config_.encoder_counts_per_degree;
    const int32_t delta = static_cast<int32_t>(position_deg * cpd);
    const uint32_t vel = degPerSecToCounts(velocity_deg_s, cpd);
    const uint32_t accel = degPerSecToCounts(acceleration_deg_s2, cpd);
    const bool ok = iface->setPositionTargetRelative(static_cast<uint8_t>(axis_id_),
                                                      delta, vel, accel);
    if (ok) moving_ = true;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::setVelocity(double velocity_deg_s, double acceleration_deg_s2) {
    applySpeedBasedPid(velocity_deg_s);
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const double cpd = config_.encoder_counts_per_degree;
    const int32_t vel = static_cast<int32_t>(velocity_deg_s * cpd);
    const uint32_t accel = degPerSecToCounts(acceleration_deg_s2, cpd);
    const bool ok = iface->setVelocityTargetPdo(static_cast<uint8_t>(axis_id_),
                                                vel, accel);
    if (ok) moving_ = true;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::setTorque(double /*torque_percent*/) {
    // STMP42SXI exposes CiA 402 torque mode (6071h, mode 0x0A); not implemented
    // in this HAL subset yet.
    return false;
}

bool CanOpenHAL::CanOpenMotor::stop() {
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const bool ok = iface->stopAxis(static_cast<uint8_t>(axis_id_));
    if (ok) moving_ = false;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::emergencyStop() {
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const bool ok = iface->emergencyStop(static_cast<uint8_t>(axis_id_));
    if (ok) { moving_ = false; enabled_ = false; }
    return ok;
}

double CanOpenHAL::CanOpenMotor::getActualPosition() const { return actual_position_; }
double CanOpenHAL::CanOpenMotor::getActualVelocity() const { return actual_velocity_; }
double CanOpenHAL::CanOpenMotor::getActualTorque() const { return actual_torque_; }
bool CanOpenHAL::CanOpenMotor::isMoving() const { return moving_; }
bool CanOpenHAL::CanOpenMotor::targetReached() const { return target_reached_; }
bool CanOpenHAL::CanOpenMotor::inErrorState() const { return error_state_; }

std::string CanOpenHAL::CanOpenMotor::getErrorString() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_message_;
}

bool CanOpenHAL::CanOpenMotor::clearErrors() {
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const bool ok = iface->clearErrors(static_cast<uint8_t>(axis_id_));
    if (ok) error_state_ = false;
    return ok;
}

bool CanOpenHAL::CanOpenMotor::zeroPosition() {
    // STMP42SXI: set the origin through the communication-given VDI level
    // (2031h:01h, bit0=VDI1 … bit15=VDI16).  The drive must have virtual VDI
    // enabled (200Ch:07h = 1) and the target VDI configured as "Set zero
    // point" (function 33) in 2017h (e.g. 2017h:03h = 33 for VDI2, logic
    // high-level-valid 2017h:04h = 0).  Toggle the level low→high→low so the
    // drive latches the zero request; the previous code only wrote the high
    // level once, so on a high-level-valid VDI a subsequent rewind never
    // produced a new edge and the counter was never reset.
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    const uint8_t axis = static_cast<uint8_t>(axis_id_);
    if (!iface->sendSDO(axis, 0x2031, 0x01, 0x0000, 2)) return false;
    if (!iface->sendSDO(axis, 0x2031, 0x01, 0x0002, 2)) return false;
    if (!iface->sendSDO(axis, 0x2031, 0x01, 0x0000, 2)) return false;

    // Verify the zero actually persisted.  The STMP42SXI "set origin" (2031h:01h)
    // is known to be TRANSIENT: 6064h reads ~0 immediately after the SDO and
    // then reverts to its previous value.  Wait briefly and confirm the counter
    // stayed near zero, so a caller (position rewind) never shifts the telescope
    // frame on a bogus zero — the root cause of the "position desync" runaway.
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    controllers::CanOpenPositionData data;
    if (!iface->getPositionData(axis, data)) {
        return false;  // cannot verify — treat as failure, never shift the frame
    }
    const double cpd = config_.encoder_counts_per_degree > 0.0
                           ? config_.encoder_counts_per_degree : 1.0;
    if (std::abs(static_cast<double>(data.actual_position)) > cpd * 360.0) {
        return false;  // zero did not persist (counter still > 1 motor turn)
    }
    // The counter just legitimately jumped to ~0.  Update the cached position
    // immediately so getActualPosition() no longer returns the pre-rewind
    // multi-turn value (which would double-count the home-offset shift done by
    // the mount controller).  The rewind_zero_pending_ flag makes the monitor
    // thread's glitch filter accept the first post-rewind PDO sample.
    actual_position_ = 0.0;
    actual_velocity_ = 0.0;
    rewind_zero_pending_ = true;
    return true;
}

bool CanOpenHAL::CanOpenMotor::home() {
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;
    return iface->startHoming(static_cast<uint8_t>(axis_id_));
}

bool CanOpenHAL::CanOpenMotor::writePidLoopRam(int loop, double kp, double ki, double kd) {
    (void)kd;
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return false;

    // STMP42SXI gain set:
    //   loop 1 (current)  -> 2001h:1Ch CurrentLoopCutoffFreq (Hz)
    //   loop 2 (speed)    -> 2008h:01h SpeedLoopGain          (scale 0.1Hz)
    //                        2008h:02h SpeedLoopIntegral       (scale 1)
    //   loop 3 (position) -> 2008h:03h PositionLoopGain       (scale 1)
    uint16_t index = 0;
    uint16_t value = 0;
    switch (loop) {
        case 1:
            index = 0x2001;
            value = static_cast<uint16_t>(kp);
            return iface->sendSDO(static_cast<uint8_t>(axis_id_), index, 0x1C, value, 2);
        case 2:
            index = 0x2008;
            value = static_cast<uint16_t>(kp * 10.0);
            if (!iface->sendSDO(static_cast<uint8_t>(axis_id_), index, 0x01, value, 2)) {
                return false;
            }
            value = static_cast<uint16_t>(ki);
            return iface->sendSDO(static_cast<uint8_t>(axis_id_), index, 0x02, value, 2);
        case 3:
            index = 0x2008;
            value = static_cast<uint16_t>(kp);
            return iface->sendSDO(static_cast<uint8_t>(axis_id_), index, 0x03, value, 2);
        default:
            return false;
    }
}

bool CanOpenHAL::CanOpenMotor::applySpeedPidSchedule(
        const std::vector<hal::SpeedPidEntry>& schedule,
        bool enabled, double update_interval_ms,
        bool /*send_speed_pid*/, bool /*send_current_pid*/, bool /*send_position_pid*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    speed_pid_schedule_ = schedule;
    speed_pid_enabled_ = enabled && !schedule.empty();
    speed_pid_update_interval_ms_ = update_interval_ms > 0.0 ? update_interval_ms : 50.0;
    // Reset the last-sent cache so the next command applies the gains for the
    // current speed band (the drive may have been re-powered meanwhile).
    last_sent_speed_pid_ = LastSentSpeedPid{};
    last_speed_pid_update_ = std::chrono::steady_clock::time_point{};
    return true;
}

void CanOpenHAL::CanOpenMotor::applySpeedBasedPid(double speed_deg_s) {
    // Snapshot the schedule state under the mutex (written by
    // applySpeedPidSchedule from another thread) so this function never reads
    // speed_pid_schedule_/last_sent_speed_pid_ without synchronization — that
    // was a data race.  The blocking SDO writes below run OUTSIDE the lock.
    bool enabled = false;
    double interval_ms = 50.0;
    std::vector<hal::SpeedPidEntry> schedule;
    LastSentSpeedPid last_sent;
    std::chrono::steady_clock::time_point last_update{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled = speed_pid_enabled_;
        schedule = speed_pid_schedule_;
        interval_ms = speed_pid_update_interval_ms_;
        last_sent = last_sent_speed_pid_;
        last_update = last_speed_pid_update_;
    }
    if (!enabled || schedule.empty()) return;

    // Convert servo degrees/second → motor shaft RPM. 1 RPM = 360°/60s = 6°/s.
    const double rpm = std::abs(speed_deg_s) / 6.0;

    // Throttle re-evaluations to the configured minimum interval to avoid
    // spamming the CAN bus with SDO writes at high command rates.
    const auto now = std::chrono::steady_clock::now();
    if (last_update.time_since_epoch().count() != 0) {
        const auto elapsed_ms =
            std::chrono::duration<double, std::milli>(now - last_update).count();
        if (elapsed_ms < interval_ms) return;
    }

    // Find the schedule entry: the largest breakpoint <= current RPM.
    // Entries are expected to be sorted ascending by speed_rpm.
    const hal::SpeedPidEntry* selected = nullptr;
    for (const auto& e : schedule) {
        if (e.speed_rpm <= rpm) {
            selected = &e;
        } else {
            break;  // table is sorted; no later entry can match either
        }
    }
    if (!selected) {
        // Speed below the first breakpoint — clamp to the first entry.
        selected = &schedule.front();
    }

    // Skip the write if the speed-loop gains already match what was last sent.
    if (selected->speed_kp == last_sent.speed_kp &&
        selected->speed_ki == last_sent.speed_ki) {
        return;
    }

    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) return;

    // Speed loop gains on STM42/STMP42SXI:
    //   2008h:01h = SpeedLoopGain (scale 0.1 Hz)
    //   2008h:02h = SpeedLoopIntegral
    const uint16_t speed_kp_reg = static_cast<uint16_t>(std::lround(selected->speed_kp * 10.0));
    const uint16_t speed_ki_reg = static_cast<uint16_t>(std::lround(selected->speed_ki));

    if (!iface->sendSDO(static_cast<uint8_t>(axis_id_), 0x2008, 0x01, speed_kp_reg, 2)) {
        return;
    }
    if (!iface->sendSDO(static_cast<uint8_t>(axis_id_), 0x2008, 0x02, speed_ki_reg, 2)) {
        return;
    }

    // Commit the last-sent cache under the mutex.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_sent_speed_pid_.speed_kp = selected->speed_kp;
        last_sent_speed_pid_.speed_ki = selected->speed_ki;
        last_speed_pid_update_ = now;
    }
}

bool CanOpenHAL::CanOpenMotor::configure(const MotorConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
    return true;
}

MotorConfig CanOpenHAL::CanOpenMotor::getConfiguration() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

void CanOpenHAL::CanOpenMotor::setPositionCallback(PositionCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    position_callback_ = std::move(callback);
}

void CanOpenHAL::CanOpenMotor::setErrorCallback(ErrorCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    error_callback_ = std::move(callback);
}

void CanOpenHAL::CanOpenMotor::setStateChangeCallback(StateChangeCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    state_change_callback_ = std::move(callback);
}

double CanOpenHAL::CanOpenMotor::getTemperature() const { return temperature_; }
double CanOpenHAL::CanOpenMotor::getCurrent() const { return current_; }
double CanOpenHAL::CanOpenMotor::getVoltage() const { return voltage_; }

uint32_t CanOpenHAL::CanOpenMotor::getOperationTime() const {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - start_time_).count());
}

void CanOpenHAL::CanOpenMotor::updateStatus(const CanOpenStatus& st) {
    const double cpd = config_.encoder_counts_per_degree > 0.0
                           ? config_.encoder_counts_per_degree : 1.0;
    const auto now = std::chrono::steady_clock::now();
    if (st.position_valid) {
        const double pos = static_cast<double>(st.actual_position) / cpd;
        // A successful zeroPosition() rewind legitimately moves the counter
        // from a large multi-turn value to ~0.  Without this, the jump guard
        // below rejects the ~0 sample and freezes actual_position_ at the
        // pre-rewind value, so the mount controller double-counts its
        // home-offset shift and commands a runaway RA slew on the next
        // tracking start (drive fault 0x1228 / EMCY 0x2300).
        if (rewind_zero_pending_.exchange(false)) {
            last_good_position_valid_ = false;
        }
        // Reject a single implausible position jump (PDO cache glitch or a
        // multi-turn counter wrap).  The monitor runs every ~pdo_update_rate
        // (100 ms); at max_slew_rate (8000°/s servo) a legitimate move is at
        // most ~800° servo per cycle.  A read that jumps far beyond that would
        // corrupt the reported position and make the tracking loop anchor its
        // RA target to the wrong value — the observed "RA axis jumps away by
        // tens of minutes and returns" glitch.  Keep the last good sample.
        constexpr double kMaxServoJumpDeg = 2000.0;
        if (last_good_position_valid_ &&
            std::abs(pos - last_good_position_) > kMaxServoJumpDeg) {
            // Ignore the glitched sample: do NOT update actual_position_.
        } else {
            actual_position_ = pos;
            last_good_position_ = pos;
            last_good_position_time_ = now;
            last_good_position_valid_ = true;

            // Derive velocity from a trailing window of accepted positions so
            // the UI still shows a rate under the PDO fast path (TPDO1 carries
            // status word + position, not velocity).  The position feedback is
            // quantized in coarse ~128-count (~0.35° servo) steps arriving
            // every ~250 ms at the sidereal servo rate, so an instantaneous
            // (pos - last)/dt derivative alternates between 0 and ~3.5 °/s
            // while the true mean rate is ~1.5 °/s.  Averaging over the
            // window recovers the true rate and removes the sawtooth spikes.
            velocity_window_[velocity_window_head_] = VelocitySample{now, pos};
            velocity_window_head_ =
                (velocity_window_head_ + 1) % kVelocityWindowSize;
            if (velocity_window_count_ < kVelocityWindowSize) {
                ++velocity_window_count_;
            }
            if (velocity_window_count_ >= 2) {
                const int oldest_idx =
                    (velocity_window_head_ - velocity_window_count_ +
                     kVelocityWindowSize) % kVelocityWindowSize;
                const auto& oldest = velocity_window_[oldest_idx];
                const double span =
                    std::chrono::duration<double>(now - oldest.time).count();
                if (span > 1e-6) {
                    position_delta_velocity_ = (pos - oldest.pos) / span;
                }
            }
        }
    }
    // Prefer the drive-reported velocity (slow SDO path).  In the PDO fast path
    // st.actual_velocity is left at 0 on purpose (reading it would block on SDO
    // and stall the monitor), so fall back to the position-derived estimate.
    if (st.actual_velocity != 0) {
        actual_velocity_ = static_cast<double>(st.actual_velocity) / cpd;
    } else {
        actual_velocity_ = position_delta_velocity_;
    }
    actual_torque_ = static_cast<double>(st.actual_current) / 10.0;
    enabled_ = st.enabled;
    moving_ = st.moving;
    target_reached_ = st.target_reached;
    error_state_ = st.fault;

    // ── "Internal limit active" diagnostic (status word bit 11) ───────────
    // The drive can report "Operation enabled, no fault" while refusing to
    // move because the target exceeds its software position limit (607Dh).
    // That yields a frozen position and trips the tracking stall detector.
    // Log the condition once per activation so the root cause is visible.
    const bool internal_limit = (st.status_word & 0x0800) != 0;
    if (internal_limit && !internal_limit_active_) {
        CANOPEN_LOG_WARN("axis {}: status word bit 11 'internal limit active' "
                         "(0x{:04X}) — drive will not move while the target exceeds "
                         "607Dh software position limit", axis_id_, st.status_word);
    }
    internal_limit_active_ = internal_limit;

    // ── Periodic drive diagnostics (every ~5 s) ──────────────────────────
    // To pin down the "drive stall during tracking" (frozen position), dump the
    // raw status word (bit12 = set-point acknowledge), the drive-reported
    // velocity, the position-delta velocity estimate and the profile velocity
    // (6081h).  This shows whether the drive is actually accepting setpoints
    // and at what profile velocity it is moving.
    const auto diag_now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(diag_now - last_diag_log_).count() >= 5.0) {
        last_diag_log_ = diag_now;
        auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
        uint32_t profile_vel = 0;
        // 606Ch (velocity actual value).  The PDO fast path does not carry it,
        // so st.actual_velocity is always 0 there.  Read it via SDO once per
        // diagnostics period (5 s) so the log distinguishes a real stall from
        // the coarse 6064h position quantisation.
        uint32_t actual_vel = 0;
        uint8_t psize = 0;
        if (iface) {
            iface->readSDO(static_cast<uint8_t>(axis_id_), 0x6081, 0x00,
                           profile_vel, psize);
            iface->readSDO(static_cast<uint8_t>(axis_id_), 0x606C, 0x00,
                           actual_vel, psize);
        }
        CANOPEN_LOG_INFO(
            "axis {} diag: sw=0x{:04X} bit12={} raw_vel={} (606Ch={}) "
            "est_vel={:.3f}°/s pos={:.1f}° 6081h={}",
            axis_id_, st.status_word, (st.status_word & 0x1000) ? 1 : 0,
            st.actual_velocity, static_cast<int32_t>(actual_vel),
            actual_velocity_.load(), actual_position_.load(),
            static_cast<int32_t>(profile_vel));
    }

    if (error_state_) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_message_ = "drive fault (status word 0x" +
                         [] (uint16_t sw) {
                             std::ostringstream os;
                             os << std::hex << sw;
                             return os.str();
                         }(st.status_word) + ")";
    }
}

// ── CanOpenEncoder ─────────────────────────────────────────────────────────

CanOpenHAL::CanOpenEncoder::CanOpenEncoder(int axis_id, uint8_t can_node_id, CanOpenHAL* parent)
    : axis_id_(axis_id), can_node_id_(can_node_id), parent_(parent),
      start_time_(std::chrono::steady_clock::now()) {}

CanOpenHAL::CanOpenEncoder::~CanOpenEncoder() = default;

bool CanOpenHAL::CanOpenEncoder::initialize(const EncoderConfig& config) {
    config_ = config;
    initialized_ = true;
    return true;
}

void CanOpenHAL::CanOpenEncoder::shutdown() { initialized_ = false; }
bool CanOpenHAL::CanOpenEncoder::isInitialized() const { return initialized_; }

EncoderReading CanOpenHAL::CanOpenEncoder::read() const {
    EncoderReading reading;
    auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
    if (!iface) {
        reading.data_valid = false;
        return reading;
    }
    const double cpd = config_.counts_per_degree > 0.0 ? config_.counts_per_degree : 1.0;

    // Fast path: take the position from the fresh TPDO1 cache (no blocking
    // SDO).  TPDO1 does not carry velocity, so that still needs one SDO read
    // (best-effort — the position stays valid even if it fails).
    int32_t cached_pos = 0;
    if (iface->getCachedPosition(static_cast<uint8_t>(axis_id_), cached_pos)) {
        reading.position_deg = static_cast<double>(cached_pos) / cpd + calibration_offset_;
        reading.raw_counts = cached_pos;
        uint32_t v = 0;
        uint8_t size = 0;
        if (iface->readSDO(static_cast<uint8_t>(axis_id_), 0x6069, 0x00, v, size)) {
            reading.velocity_deg_s = static_cast<double>(static_cast<int32_t>(v)) / cpd;
        }
        reading.data_valid = true;
        reading.timestamp = std::chrono::steady_clock::now();
        total_readings_++;
        return reading;
    }

    // Slow path: full SDO read (position + demand + velocity) when no fresh
    // cache sample is available.
    controllers::CanOpenPositionData data;
    if (!iface->getPositionData(static_cast<uint8_t>(axis_id_), data)) {
        reading.data_valid = false;
        error_count_++;
        return reading;
    }
    reading.position_deg = static_cast<double>(data.actual_position) / cpd
                           + calibration_offset_;
    reading.velocity_deg_s = static_cast<double>(data.actual_velocity) / cpd;
    reading.raw_counts = data.actual_position;
    reading.data_valid = true;
    reading.timestamp = std::chrono::steady_clock::now();
    total_readings_++;
    return reading;
}

bool CanOpenHAL::CanOpenEncoder::isDataValid() const { return true; }
double CanOpenHAL::CanOpenEncoder::getUpdateRate() const { return 100.0; }

bool CanOpenHAL::CanOpenEncoder::calibrate(double reference_position_deg) {
    // STMP42SXI home offset is applied in the drive (607Ch). Here we track a
    // software offset so read() can report the calibrated position.
    calibration_offset_ = reference_position_deg;
    return true;
}

bool CanOpenHAL::CanOpenEncoder::autoCalibrate() { return false; }
double CanOpenHAL::CanOpenEncoder::getCalibrationOffset() const { return calibration_offset_; }
void CanOpenHAL::CanOpenEncoder::setCalibrationOffset(double offset_deg) { calibration_offset_ = offset_deg; }
bool CanOpenHAL::CanOpenEncoder::saveCalibration() { return true; }
bool CanOpenHAL::CanOpenEncoder::loadCalibration() { return true; }

EncoderType CanOpenHAL::CanOpenEncoder::getType() const { return EncoderType::ABSOLUTE; }
EncoderInterface CanOpenHAL::CanOpenEncoder::getInterface() const {
    return EncoderInterface::SSI;
}
uint32_t CanOpenHAL::CanOpenEncoder::getResolution() const { return config_.resolution; }
double CanOpenHAL::CanOpenEncoder::getCountsPerDegree() const { return config_.counts_per_degree; }

void CanOpenHAL::CanOpenEncoder::setReadingCallback(ReadingCallback callback) {
    reading_callback_ = std::move(callback);
}
void CanOpenHAL::CanOpenEncoder::setErrorCallback(ErrorCallback callback) {
    error_callback_ = std::move(callback);
}

uint32_t CanOpenHAL::CanOpenEncoder::getTotalReadings() const { return total_readings_; }
uint32_t CanOpenHAL::CanOpenEncoder::getErrorCount() const { return error_count_; }
double CanOpenHAL::CanOpenEncoder::getUptime() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time_).count();
}
std::string CanOpenHAL::CanOpenEncoder::getDiagnostics() const {
    return "CANopen absolute encoder (6064h)";
}
bool CanOpenHAL::CanOpenEncoder::synchronize() { return true; }
bool CanOpenHAL::CanOpenEncoder::isSynchronized() const { return true; }

// ── CanOpenSafetyMonitor ───────────────────────────────────────────────────

CanOpenHAL::CanOpenSafetyMonitor::CanOpenSafetyMonitor(CanOpenHAL* parent)
    : parent_(parent) {}

CanOpenHAL::CanOpenSafetyMonitor::~CanOpenSafetyMonitor() = default;

bool CanOpenHAL::CanOpenSafetyMonitor::initialize(const SafetyConfig& config) {
    config_ = config;
    initialized_ = true;
    return true;
}

void CanOpenHAL::CanOpenSafetyMonitor::shutdown() { initialized_ = false; }
bool CanOpenHAL::CanOpenSafetyMonitor::isInitialized() const { return initialized_; }

SafetyStatus CanOpenHAL::CanOpenSafetyMonitor::getStatus() const {
    SafetyStatus status;
    status.overall_state = SafetyStatus::State::NORMAL;
    if (!parent_) return status;
    for (int axis = 0; axis < 2; ++axis) {
        const auto st = parent_->lastStatus(axis);
        // Communication is healthy only while fresh TPDO1 telemetry is
        // arriving.  A non-zero (possibly stale) status word is NOT enough —
        // that was the source of "enabled, no fault, frozen position".
        status.axes_status[axis].communication_ok = parent_->isStatusFresh(axis);
        status.axes_status[axis].temperature_ok = true;
        status.axes_status[axis].current_ok = true;
        status.axes_status[axis].voltage_ok = true;
        if (st.fault) {
            status.axes_status[axis].limits_ok = false;
            std::ostringstream os;
            os << "drive fault (status word 0x" << std::hex << st.status_word << std::dec
               << " [" << statusWordBits(st.status_word) << "]"
               << ", pos=" << st.actual_position
               << ", vel=" << st.actual_velocity
               << ", cur=" << st.actual_current;
            uint16_t emcy_code = 0;
            auto* iface = parent_ ? parent_->getCanInterface() : nullptr;
            if (iface && iface->getLastEmergency(static_cast<uint8_t>(axis), emcy_code)) {
                os << ", emcy=0x" << std::hex << emcy_code << std::dec;
            }
            os << ")";
            status.axes_status[axis].error_message = os.str();
            status.overall_state = SafetyStatus::State::ERROR;
        }
    }
    return status;
}

bool CanOpenHAL::CanOpenSafetyMonitor::checkLimits(int /*axis_id*/) { return true; }

bool CanOpenHAL::CanOpenSafetyMonitor::emergencyStop(int axis_id) {
    if (!parent_ || !parent_->getCanInterface()) return false;
    return parent_->getCanInterface()->emergencyStop(static_cast<uint8_t>(axis_id));
}

bool CanOpenHAL::CanOpenSafetyMonitor::clearErrors(int axis_id) {
    if (!parent_ || !parent_->getCanInterface()) return false;
    return parent_->getCanInterface()->clearErrors(static_cast<uint8_t>(axis_id));
}

void CanOpenHAL::CanOpenSafetyMonitor::setLimitCallback(LimitCallback callback) {
    limit_callback_ = std::move(callback);
}
void CanOpenHAL::CanOpenSafetyMonitor::setErrorCallback(ErrorCallback callback) {
    error_callback_ = std::move(callback);
}
std::string CanOpenHAL::CanOpenSafetyMonitor::getDiagnostics() const {
    return "CANopen safety monitor (heartbeat/EMCY)";
}

// ── CanOpenHAL ─────────────────────────────────────────────────────────────

CanOpenHAL::CanOpenHAL(std::unique_ptr<controllers::ICanOpenInterface> can_iface)
    : can_iface_(std::move(can_iface)) {}

CanOpenHAL::~CanOpenHAL() {
    shutdown();
}

bool CanOpenHAL::initialize(const HALConfig& config) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) return true;
    config_ = config;
    if (!can_iface_) return false;

    controllers::ICanOpenInterface::Config iface_config;
    iface_config.library = config.canopen.library;
    iface_config.interface_name = config.canopen.interface_name;
    iface_config.bitrate = config.canopen.bitrate;
    iface_config.node_id = config.canopen.node_id;
    iface_config.sdo_timeout_ms = config.canopen.sdo_timeout_ms;
    iface_config.pdo_update_rate = config.canopen.pdo_update_rate;
    iface_config.accel_mode = config.canopen.accel_mode;
    iface_config.pdo_config_enabled = config.canopen.pdo_config_enabled;
    iface_config.pdo_fast_path = config.canopen.pdo_fast_path;
    iface_config.pdo_velocity_mapping = config.canopen.pdo_velocity_mapping;
    iface_config.position_rewind_enabled = config.canopen.position_rewind_enabled;
    iface_config.position_rewind_interval_seconds = config.canopen.position_rewind_interval_seconds;
    iface_config.position_rewind_threshold_percent = config.canopen.position_rewind_threshold_percent;

    // Build axis_id -> node_id mapping.
    iface_config.axis_node_ids.clear();
    for (const auto& axis : config.axes) {
        iface_config.axis_node_ids.push_back(axis.can_node_id);
    }

    if (!can_iface_->initialize(iface_config)) return false;

    for (const auto& axis : config.axes) {
        const int axis_id = axis.id;
        if (axis_id < 0 || axis_id >= 2) continue;
        motors_[axis_id] = std::make_unique<CanOpenMotor>(axis_id, axis.can_node_id, this);
        motors_[axis_id]->configure(axis.motor_config);
        // Install the speed-dependent speed-loop PID gain schedule (volatile
        // RAM writes applied on the next setPosition()/setVelocity() command).
        motors_[axis_id]->applySpeedPidSchedule(
            config.canopen.speed_pid_schedule,
            config.canopen.speed_pid_adaptation_enabled,
            config.canopen.speed_pid_adaptation_update_ms,
            true, false, false);
        encoders_[axis_id] = std::make_unique<CanOpenEncoder>(axis_id, axis.can_node_id, this);
        encoders_[axis_id]->initialize(axis.encoder_config);

        // Enable heartbeat producer so the NMT monitor can detect the node.
        if (config.canopen.enable_nmt) {
            can_iface_->setHeartbeatPeriod(static_cast<uint8_t>(axis_id),
                                           static_cast<uint16_t>(config.canopen.heartbeat_period_ms));
        }
        // Configure PDO mapping (TPDO1: 6041h+6064h, RPDO2: 6040h+607Ah).
        // Enabled by either the legacy flag or the new PDO fast path.
        if (config.canopen.pdo_config_enabled || config.canopen.pdo_fast_path) {
            can_iface_->configurePdo(static_cast<uint8_t>(axis_id), true);
        }
    }

    initialized_ = true;
    return true;
}

void CanOpenHAL::shutdown() {
    stop();
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        if (can_iface_) can_iface_->shutdown();
        initialized_ = false;
    }
}

bool CanOpenHAL::isInitialized() const { return initialized_; }

std::unique_ptr<MotorControl> CanOpenHAL::createMotorControl(int axis_id) {
    if (axis_id < 0 || axis_id >= 2 || !motors_[axis_id]) return nullptr;
    return std::make_unique<CanOpenMotorProxy>(motors_[axis_id].get());
}

std::unique_ptr<EncoderReader> CanOpenHAL::createEncoderReader(int axis_id) {
    if (axis_id < 0 || axis_id >= 2 || !encoders_[axis_id]) return nullptr;
    return std::make_unique<CanOpenEncoderProxy>(encoders_[axis_id].get());
}

std::unique_ptr<SafetyMonitor> CanOpenHAL::createSafetyMonitor() {
    return std::make_unique<CanOpenSafetyMonitor>(this);
}

std::unique_ptr<SensorInterface> CanOpenHAL::createSensorInterface() {
    // STMP42SXI does not expose environment sensors.
    return nullptr;
}

std::string CanOpenHAL::getPlatformName() const { return "CANopen/CiA 402 (STMP42SXI)"; }
std::string CanOpenHAL::getHardwareVersion() const { return "STMP42SXI"; }

std::vector<HALFeature> CanOpenHAL::getSupportedFeatures() const {
    return { HALFeature::FIELD_BUS_SUPPORT, HALFeature::TRAJECTORY_CONTROL,
             HALFeature::ENCODER_FEEDBACK, HALFeature::SAFETY_MONITORING,
             HALFeature::REAL_TIME_CONTROL };
}

bool CanOpenHAL::supportsFeature(HALFeature feature) const {
    const auto features = getSupportedFeatures();
    return std::find(features.begin(), features.end(), feature) != features.end();
}

bool CanOpenHAL::start() {
    if (!initialized_) return false;
    if (running_) return true;
    running_ = true;
    monitor_thread_ = std::thread(&CanOpenHAL::monitorLoop, this);
    // Best-effort realtime promotion: keeps the TPDO1 cache fresh with low
    // jitter so the tracking io thread reads timely telemetry.
    if (config_.canopen.io_realtime) {
        utils::setThreadRealtime(monitor_thread_, config_.canopen.io_realtime_priority);
    }
    return true;
}

bool CanOpenHAL::stop() {
    if (!running_) return true;
    running_ = false;
    if (monitor_thread_.joinable()) monitor_thread_.join();
    return true;
}

bool CanOpenHAL::isRunning() const { return running_; }

std::string CanOpenHAL::getStatus() const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    std::ostringstream os;
    for (int axis = 0; axis < 2; ++axis) {
        os << "axis" << axis
           << " enabled=" << (last_status_[axis].enabled ? 1 : 0)
           << " moving=" << (last_status_[axis].moving ? 1 : 0)
           << " reached=" << (last_status_[axis].target_reached ? 1 : 0)
           << " fault=" << (last_status_[axis].fault ? 1 : 0) << "; ";
    }
    return os.str();
}

std::string CanOpenHAL::getErrorMessages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_error_;
}

void CanOpenHAL::clearErrors() {
    if (can_iface_) {
        for (int axis = 0; axis < 2; ++axis) {
            can_iface_->clearErrors(static_cast<uint8_t>(axis));
        }
    }
}

controllers::CanOpenStatus CanOpenHAL::lastStatus(int axis_id) const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    if (axis_id < 0 || axis_id >= 2) return {};
    return last_status_[axis_id];
}

bool CanOpenHAL::isStatusFresh(int axis_id) const {
    std::lock_guard<std::mutex> lock(status_mutex_);
    if (axis_id < 0 || axis_id >= 2) return false;
    const auto t = last_status_time_[axis_id];
    if (t.time_since_epoch().count() == 0) return false;  // never updated
    // The monitor loop publishes every pdo_update_rate (100 ms); allow ~3
    // periods of jitter before declaring the telemetry stale.
    return std::chrono::steady_clock::now() - t <= std::chrono::milliseconds(300);
}

void CanOpenHAL::monitorLoop() {
    while (running_) {
        if (can_iface_) can_iface_->pollEvents();

        const bool fast = can_iface_ && can_iface_->pdoFastPathEnabled();
        for (int axis = 0; axis < 2; ++axis) {
            if (!motors_[axis]) continue;

            // Drive reset (boot-up) recovery: the node came back
            // Pre-Operational with factory PDO mapping, so cached mode/PDO
            // state is stale.  Re-run PDO configuration and the full CiA 402
            // enable before reading status again.
            if (can_iface_ &&
                can_iface_->nodeResetDetected(static_cast<uint8_t>(axis))) {
                CANOPEN_LOG_WARN("axis {}: drive boot-up detected — re-configuring and re-enabling", axis);
                can_iface_->acknowledgeNodeReset(static_cast<uint8_t>(axis));
                can_iface_->resetNodeCaches(static_cast<uint8_t>(axis));
                if (config_.canopen.pdo_config_enabled || config_.canopen.pdo_fast_path) {
                    can_iface_->configurePdo(static_cast<uint8_t>(axis), true);
                }
                try {
                    motors_[axis]->enable();
                } catch (const std::exception& e) {
                    CANOPEN_LOG_WARN("axis {}: re-enable after boot-up failed: {}", axis, e.what());
                }
            }

            controllers::CanOpenStatus st;
            bool ok = false;
            if (can_iface_) {
                // Fast path: publish the TPDO1 cache with no CAN exchange at all.
                ok = fast ? can_iface_->getCachedDriveStatus(static_cast<uint8_t>(axis), st)
                          : can_iface_->getDriveStatus(static_cast<uint8_t>(axis), st);
            }
            if (ok) {
                motors_[axis]->updateStatus(st);
                {
                    std::lock_guard<std::mutex> lock(status_mutex_);
                    last_status_[axis] = st;
                    last_status_time_[axis] = std::chrono::steady_clock::now();
                }
            } else if (!fast) {
                // Only report a failure when an actual SDO read was attempted;
                // with the fast path a merely-not-yet-fresh cache is not an error.
                std::lock_guard<std::mutex> lock(mutex_);
                last_error_ = "CANopen status read failed for axis " + std::to_string(axis);
            }
        }
        // 1 ms floor (pdo_update_rate is in ms): the cache-only fast path can be
        // polled far faster than the previous 10 ms clamp permitted.
        const uint32_t interval = std::max<uint32_t>(1, config_.canopen.pdo_update_rate);
        std::this_thread::sleep_for(std::chrono::milliseconds(interval));
    }
}

} // namespace hal
} // namespace astro_mount
