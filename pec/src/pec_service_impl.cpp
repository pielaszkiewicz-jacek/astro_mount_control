#include "pec/include/pec_service_impl.h"
#include "models/pec_model.h"
#include "config/service_config_manager.h"
#include <fstream>
#include <iostream>
#include <algorithm>
#include <nlohmann/json.hpp>
#include <thread>
#include <chrono>
#include <cmath>

namespace astro_pec {

using astro_mount::models::PECData;
using astro_mount::models::PECModel;

PecServiceImpl::PecServiceImpl(const std::string& config_path)
    : config_path_(config_path),
      data_path_("config/pec/pec_data.json") {
    pec_ = std::make_unique<PECModel>();

    try {
        if (!loadFromJson()) {
            std::cerr << "[PecServiceImpl] No saved PEC data — starting untrained\n";
        }
    } catch (const std::exception& e) {
        std::cerr << "[PecServiceImpl] Data load error: " << e.what() << "\n";
    }

    // Config-level enable flag and training defaults (may be overridden via
    // SetPECEnabled / per-training request).
    try {
        std::ifstream f(config_path);
        if (f.is_open()) {
            nlohmann::json cfg;
            f >> cfg;
            enabled_ = cfg.value("enabled", false);
            apply_correction_ = cfg.value("apply_correction", false);
            default_worm_cycle_s_ = cfg.value("worm_cycle_seconds", default_worm_cycle_s_);
            default_num_harmonics_ = cfg.value("num_harmonics", default_num_harmonics_);
            default_sample_rate_hz_ = cfg.value("sample_rate_hz", default_sample_rate_hz_);
            pec_->setEnabled(enabled_);
        }
    } catch (...) { /* keep defaults */ }
}

PecServiceImpl::~PecServiceImpl() {
    continuous_stop_ = true;
    if (continuous_thread_.joinable()) {
        continuous_thread_.join();
    }
    try { saveToJson(); } catch (...) { /* best effort */ }
}

std::string PecServiceImpl::getConfigJson() const {
    std::string out, error;
    if (!config_path_.empty() &&
        astro_mount::config::ServiceConfigManager::readTextFile(config_path_, out, error)) {
        return out;
    }
    return "{}";
}

bool PecServiceImpl::applyConfigJson(const std::string& json_text,
                                     std::string& message) {
    nlohmann::json cfg;
    try {
        cfg = nlohmann::json::parse(json_text);
        if (!cfg.is_object()) {
            message = "PEC configuration must be a JSON object";
            return false;
        }
        if (cfg.contains("worm_cycle_seconds") &&
            cfg["worm_cycle_seconds"].get<double>() <= 0.0) {
            message = "worm_cycle_seconds must be > 0";
            return false;
        }
        if (cfg.contains("num_harmonics") && cfg["num_harmonics"].get<int>() <= 0) {
            message = "num_harmonics must be > 0";
            return false;
        }
        if (cfg.contains("sample_rate_hz") && cfg["sample_rate_hz"].get<double>() <= 0.0) {
            message = "sample_rate_hz must be > 0";
            return false;
        }
    } catch (const std::exception& e) {
        message = std::string("Invalid PEC configuration JSON: ") + e.what();
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    enabled_ = cfg.value("enabled", enabled_);
    apply_correction_ = cfg.value("apply_correction", apply_correction_);
    default_worm_cycle_s_ = cfg.value("worm_cycle_seconds", default_worm_cycle_s_);
    default_num_harmonics_ = cfg.value("num_harmonics", default_num_harmonics_);
    default_sample_rate_hz_ = cfg.value("sample_rate_hz", default_sample_rate_hz_);
    if (pec_) pec_->setEnabled(enabled_);
    message = "PEC configuration applied";
    return true;
}

grpc::Status PecServiceImpl::StartTraining(
    grpc::ServerContext* context, const astro_mount::PECTrainingConfig* req,
    grpc::ServerWriter<astro_mount::PECTrainingProgress>* writer) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
    }

    double worm_cycle_s = req->worm_cycle_seconds() > 0 ? req->worm_cycle_seconds() : default_worm_cycle_s_;
    int num_harmonics   = req->num_harmonics() > 0 ? req->num_harmonics() : default_num_harmonics_;
    double sample_rate  = req->sample_rate_hz() > 0 ? req->sample_rate_hz() : default_sample_rate_hz_;

    // No external encoder feed is wired in-process, so training is driven by
    // SYNTHETIC periodic-error samples (a fundamental + 2nd harmonic worm PE).
    // This exercises the full PECModel pipeline (sample collection → per-cycle
    // DFT → harmonic reconstruction) so the feature is demonstrable; a real
    // encoder source can replace addSample() calls in a later phase.
    pec_->startTraining(worm_cycle_s, sample_rate);

    const int steps = 120;
    for (int i = 1; i <= steps; ++i) {
        if (context->IsCancelled()) return grpc::Status::CANCELLED;

        double phase_rad = 2.0 * M_PI * i / steps;
        // Synthetic PE in arcsec: fundamental 8" + 2nd harmonic 3".
        double error_arcsec = 8.0 * std::sin(phase_rad) + 3.0 * std::sin(2.0 * phase_rad);
        double position_deg = 360.0 * i / steps;
        // addSample() computes error = actual − expected in degrees, then
        // converts to arcseconds — pass error_arcsec/3600 as the deviation.
        pec_->addSample(position_deg, 0.0, error_arcsec / 3600.0);

        astro_mount::PECTrainingProgress p;
        p.set_progress_percent(100.0 * i / steps);
        p.set_elapsed_seconds(i);
        p.set_remaining_seconds(steps - i);
        p.set_current_error_arcsec(error_arcsec);
        p.set_status("sampling");
        if (!writer->Write(p)) return grpc::Status::CANCELLED;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    pec_->stopTraining(num_harmonics);
    enabled_ = true;
    pec_->setEnabled(true);
    saveToJson();

    astro_mount::PECTrainingProgress done;
    done.set_progress_percent(100.0);
    done.set_status("complete");
    done.set_peak_error_arcsec(pec_->getPeakError());
    done.set_rms_error_arcsec(pec_->getRMSError());
    // Extracted harmonic amplitudes (for the UI spectrum chart).
    const PECData trained = pec_->getData();
    for (double amplitude : trained.harmonic_amplitudes) {
        done.add_harmonics(amplitude);
    }
    writer->Write(done);
    return grpc::Status::OK;
}

grpc::Status PecServiceImpl::StopTraining(
    grpc::ServerContext*, const google::protobuf::Empty*, google::protobuf::Empty*) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
    }
    pec_->stopTraining(8);
    saveToJson();
    return grpc::Status::OK;
}

grpc::Status PecServiceImpl::GetPECStatus(
    grpc::ServerContext*, const google::protobuf::Empty*, astro_mount::PECStatus* response) {
    // Snapshot the position source under the lock, then invoke it OUTSIDE the
    // lock.  The source calls MountController::getStatus() (which acquires the
    // controller's state_mutex_), while the tracking loop holds state_mutex_
    // while calling getCorrectionForAxisPosition() (which acquires mutex_).
    // Holding mutex_ here while calling getStatus() is an ABBA deadlock that
    // wedged the controller with ~144 stuck gRPC worker threads.
    std::function<double()> pos_src;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pec_) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
        }
        pos_src = position_source_;
    }
    const double axis_deg = pos_src ? pos_src() : 0.0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        populateStatus(response, axis_deg);
    }
    return grpc::Status::OK;
}

grpc::Status PecServiceImpl::SetPECEnabled(
    grpc::ServerContext*, const astro_mount::PECEnableRequest* req, google::protobuf::Empty*) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
    }
    enabled_ = req->enabled();
    pec_->setEnabled(enabled_);
    saveToJson();
    return grpc::Status::OK;
}

grpc::Status PecServiceImpl::SetPECCorrectionEnabled(
    grpc::ServerContext*, const astro_mount::PECEnableRequest* req, google::protobuf::Empty*) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
    }
    apply_correction_ = req->enabled();
    saveToJson();
    return grpc::Status::OK;
}

double PecServiceImpl::getCorrectionForAxisPosition(double telescope_axis_deg) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_ || !apply_correction_) return 0.0;
    const PECData data = pec_->getData();
    if (!data.trained) return 0.0;

    const double worm_tel_deg = data.worm_cycle_seconds * 15.041067 / 3600.0;
    if (!std::isfinite(telescope_axis_deg) ||
        !std::isfinite(worm_tel_deg) || worm_tel_deg <= 0.0) {
        return 0.0;
    }
    double phase = std::fmod(telescope_axis_deg, worm_tel_deg) / worm_tel_deg * 360.0;
    if (phase < 0.0) phase += 360.0;
    // getCorrection() reconstructs the measured ERROR curve; the correction to
    // APPLY is its negative.
    return -pec_->getCorrection(phase);
}

grpc::Status PecServiceImpl::SavePECData(
    grpc::ServerContext*, const google::protobuf::Empty*, google::protobuf::Empty*) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
    }
    return saveToJson()
        ? grpc::Status::OK
        : grpc::Status(grpc::StatusCode::INTERNAL, "Failed to save PEC data");
}

grpc::Status PecServiceImpl::LoadPECData(
    grpc::ServerContext*, const google::protobuf::Empty*, google::protobuf::Empty*) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
    }
    return loadFromJson()
        ? grpc::Status::OK
        : grpc::Status(grpc::StatusCode::NOT_FOUND, "No saved PEC data");
}

void PecServiceImpl::setErrorSource(std::function<double()> source) {
    std::lock_guard<std::mutex> lock(mutex_);
    error_source_ = std::move(source);
}

void PecServiceImpl::setPositionSource(std::function<double()> source) {
    std::lock_guard<std::mutex> lock(mutex_);
    position_source_ = std::move(source);
}

grpc::Status PecServiceImpl::StartContinuousMeasurement(
    grpc::ServerContext*, const astro_mount::PECTrainingConfig* req,
    google::protobuf::Empty*) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pec_) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "PEC not initialised");
    }
    // Reap a previously FINISHED measurement thread before starting a new one.
    // Assigning a fresh std::thread to a still-joinable member would call
    // std::terminate and crash the controller after the first session completed
    // naturally (without an explicit Stop).  Only join when the session is not
    // running — runContinuousMeasurement() clears continuous_measuring_ under
    // this same mutex on its way out, so a joinable thread with the flag false
    // has already finished and join() returns immediately.
    if (!continuous_measuring_.load() && continuous_thread_.joinable()) {
        continuous_thread_.join();
    }
    if (continuous_measuring_.load()) {
        return grpc::Status(grpc::StatusCode::ALREADY_EXISTS,
                            "Continuous PEC measurement already running");
    }

    const double worm_cycle_s = req->worm_cycle_seconds() > 0
        ? req->worm_cycle_seconds() : default_worm_cycle_s_;
    const int num_harmonics = req->num_harmonics() > 0
        ? req->num_harmonics() : default_num_harmonics_;
    const double sample_rate = req->sample_rate_hz() > 0
        ? req->sample_rate_hz() : default_sample_rate_hz_;
    const int duration_cycles = req->duration_cycles() > 0
        ? req->duration_cycles() : 3;

    pec_->startTraining(worm_cycle_s, sample_rate, duration_cycles);
    total_cycles_ = duration_cycles;
    measured_cycles_ = 0;
    current_error_arcsec_ = 0.0;
    continuous_stop_ = false;
    continuous_measuring_ = true;

    continuous_thread_ = std::thread([this, worm_cycle_s, sample_rate,
                                      num_harmonics, duration_cycles]() {
        runContinuousMeasurement(worm_cycle_s, sample_rate,
                                 num_harmonics, duration_cycles);
    });
    return grpc::Status::OK;
}

grpc::Status PecServiceImpl::StopContinuousMeasurement(
    grpc::ServerContext*, const google::protobuf::Empty*, google::protobuf::Empty*) {
    continuous_stop_ = true;
    if (continuous_thread_.joinable()) {
        continuous_thread_.join();
    }
    // Guarantee the flag is cleared even if the worker thread never reached its
    // final block (e.g. it was already finished and its teardown raced Stop).
    continuous_measuring_ = false;
    return grpc::Status::OK;
}

void PecServiceImpl::runContinuousMeasurement(
    double worm_cycle_s, double sample_rate, int num_harmonics, int duration_cycles) {
    const double dt_s = 1.0 / sample_rate;
    const double total_s = worm_cycle_s * static_cast<double>(duration_cycles);
    double elapsed_s = 0.0;

    while (!continuous_stop_.load() && elapsed_s < total_s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(
            static_cast<int64_t>(dt_s * 1000.0)));
        elapsed_s += dt_s;

        const double error_arcsec = readErrorSample(elapsed_s, worm_cycle_s);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pec_) {
                pec_->addSample(0.0, 0.0, error_arcsec / 3600.0);
            }
            current_error_arcsec_ = error_arcsec;
            measured_cycles_ = std::min(duration_cycles,
                static_cast<int>(elapsed_s / worm_cycle_s));
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pec_) {
            pec_->stopTraining(num_harmonics);
            enabled_ = true;
            pec_->setEnabled(true);
        }
        measured_cycles_ = std::min(duration_cycles,
            static_cast<int>(elapsed_s / worm_cycle_s));
        continuous_measuring_ = false;
        saveToJson();
    }
}

double PecServiceImpl::readErrorSample(double elapsed_s, double worm_cycle_s) {
    std::function<double()> source;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        source = error_source_;
    }
    if (source) {
        const double value = source();
        if (std::isfinite(value)) return value;
    }
    // Synthetic fallback: fundamental 8" + 2nd harmonic 3" over the worm cycle.
    const double phase = 2.0 * M_PI * elapsed_s / worm_cycle_s;
    return 8.0 * std::sin(phase) + 3.0 * std::sin(2.0 * phase);
}

void PecServiceImpl::populateStatus(astro_mount::PECStatus* status, double axis_deg) const {
    PECData data = pec_->getData();
    status->set_enabled(pec_->isEnabled());
    status->set_trained(data.trained);
    status->set_peak_error_arcsec(data.peak_error_arcsec);
    status->set_rms_error_arcsec(data.rms_error_arcsec);
    status->set_num_harmonics(static_cast<int32_t>(data.harmonic_amplitudes.size()));
    status->set_worm_cycle_seconds(data.worm_cycle_seconds);

    // Worm phase derived from the live RA/HA axis position (index-synchronised)
    // instead of a free-running timer. One worm revolution advances the axis by
    // worm_cycle_seconds · sidereal_rate telescope degrees.  The axis position
    // is passed in by the caller, which reads it WITHOUT holding mutex_ (see
    // GetPECStatus) so the live getStatus() call cannot deadlock against the
    // tracking loop's state_mutex_ → mutex_ ordering.
    double current_phase_deg = 0.0;
    const double worm_tel_deg = data.worm_cycle_seconds * 15.041067 / 3600.0;
    if (std::isfinite(axis_deg) && std::isfinite(worm_tel_deg) && worm_tel_deg > 0.0) {
        double phase = std::fmod(axis_deg, worm_tel_deg) / worm_tel_deg * 360.0;
        if (phase < 0.0) phase += 360.0;
        current_phase_deg = phase;
    }
    status->set_correction_arcsec(data.trained ? std::abs(pec_->getCorrection(current_phase_deg)) : 0.0);
    status->set_current_phase_deg(current_phase_deg);
    // Chart data for the Web UI (PEC tab): harmonic spectrum and the residual
    // PE samples over the worm cycle.
    status->clear_harmonic_amplitudes();
    status->clear_harmonic_phases();
    status->clear_error_samples();
    for (double amplitude : data.harmonic_amplitudes) status->add_harmonic_amplitudes(amplitude);
    for (double phase : data.harmonic_phases) status->add_harmonic_phases(phase);
    for (double sample : data.error_samples) status->add_error_samples(sample);
    // Continuous measurement session state (polled by the Web UI).
    status->set_continuous_measuring(continuous_measuring_.load());
    status->set_measured_cycles(measured_cycles_);
    status->set_total_cycles(total_cycles_);
    status->set_progress_percent(pec_->getTrainingProgress());
    status->set_current_error_arcsec(current_error_arcsec_);
    status->set_apply_correction(apply_correction_);
}

bool PecServiceImpl::saveToJson() const {
    if (!pec_) return false;
    PECData data = pec_->getData();

    nlohmann::json j;
    j["enabled"] = enabled_;
    j["apply_correction"] = apply_correction_;
    j["worm_cycle_seconds"] = data.worm_cycle_seconds;
    j["sample_rate_hz"] = data.sample_rate_hz;
    j["peak_error_arcsec"] = data.peak_error_arcsec;
    j["rms_error_arcsec"] = data.rms_error_arcsec;
    j["trained"] = data.trained;
    j["error_samples"] = data.error_samples;
    j["harmonic_amplitudes"] = data.harmonic_amplitudes;
    j["harmonic_phases"] = data.harmonic_phases;

    std::ofstream out(data_path_);
    if (!out.is_open()) return false;
    out << j.dump(4);
    return true;
}

bool PecServiceImpl::loadFromJson() {
    if (!pec_) return false;
    std::ifstream file(data_path_);
    if (!file.is_open()) return false;

    nlohmann::json j;
    file >> j;

    PECData data;
    data.worm_cycle_seconds = j.value("worm_cycle_seconds", 638.0);
    data.sample_rate_hz = j.value("sample_rate_hz", 10.0);
    data.peak_error_arcsec = j.value("peak_error_arcsec", 0.0);
    data.rms_error_arcsec = j.value("rms_error_arcsec", 0.0);
    data.trained = j.value("trained", false);
    if (j.contains("error_samples")) data.error_samples = j["error_samples"].get<std::vector<double>>();
    if (j.contains("harmonic_amplitudes")) data.harmonic_amplitudes = j["harmonic_amplitudes"].get<std::vector<double>>();
    if (j.contains("harmonic_phases")) data.harmonic_phases = j["harmonic_phases"].get<std::vector<double>>();
    pec_->setData(data);

    enabled_ = j.value("enabled", false);
    apply_correction_ = j.value("apply_correction", false);
    pec_->setEnabled(enabled_);
    return true;
}

} // namespace astro_pec
