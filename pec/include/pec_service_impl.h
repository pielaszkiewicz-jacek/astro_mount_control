#ifndef PEC_SERVICE_IMPL_H
#define PEC_SERVICE_IMPL_H

#include <memory>
#include <mutex>
#include <string>
#include <atomic>
#include <functional>
#include <thread>
#include <grpcpp/grpcpp.h>
#include "proto/pec.grpc.pb.h"

namespace astro_mount { namespace models { class PECModel; } }

/**
 * @brief gRPC implementation of the PEC service (P2).
 *
 * Wraps the PECModel (training → DFT → harmonic correction) and exposes it
 * over gRPC. Hosted in-process inside the mount controller on the unified
 * gRPC port (50051), like the dome/derotator/focuser subsystems.
 *
 * Training is driven by synthetic periodic-error samples when no external
 * encoder source is wired up, so the full pipeline (sample collection → FFT →
 * harmonic reconstruction) is demonstrable end-to-end.
 */
namespace astro_pec {

class PecServiceImpl final : public astro_mount::PECService::Service {
public:
    explicit PecServiceImpl(const std::string& config_path);
    ~PecServiceImpl() override;

    grpc::Status StartTraining(grpc::ServerContext* context,
                               const astro_mount::PECTrainingConfig* request,
                               grpc::ServerWriter<astro_mount::PECTrainingProgress>* writer) override;

    grpc::Status StopTraining(grpc::ServerContext* context,
                              const google::protobuf::Empty* request,
                              google::protobuf::Empty* response) override;

    grpc::Status GetPECStatus(grpc::ServerContext* context,
                              const google::protobuf::Empty* request,
                              astro_mount::PECStatus* response) override;

    grpc::Status SetPECEnabled(grpc::ServerContext* context,
                                const astro_mount::PECEnableRequest* request,
                                google::protobuf::Empty* response) override;

    grpc::Status SetPECCorrectionEnabled(grpc::ServerContext* context,
                                          const astro_mount::PECEnableRequest* request,
                                          google::protobuf::Empty* response) override;

    /// Return the PEC correction to APPLY (arcsec) for the given RA/HA axis
    /// telescope position [deg]. Returns 0 when correction is disabled,
    /// untrained, or the position is invalid. Sign: negative of the reconstructed
    /// error curve.
    double getCorrectionForAxisPosition(double telescope_axis_deg);

    grpc::Status SavePECData(grpc::ServerContext* context,
                             const google::protobuf::Empty* request,
                             google::protobuf::Empty* response) override;

    grpc::Status LoadPECData(grpc::ServerContext* context,
                              const google::protobuf::Empty* request,
                              google::protobuf::Empty* response) override;

    grpc::Status StartContinuousMeasurement(grpc::ServerContext* context,
                                            const astro_mount::PECTrainingConfig* request,
                                            google::protobuf::Empty* response) override;

    grpc::Status StopContinuousMeasurement(grpc::ServerContext* context,
                                           const google::protobuf::Empty* request,
                                           google::protobuf::Empty* response) override;

    /// Install a live PEC error source returning arcseconds. When null (default),
    /// continuous measurement falls back to a synthetic periodic signal.
    void setErrorSource(std::function<double()> source);

    /// Install a source returning the RA/HA axis position in TELESCOPE degrees.
    /// Used to derive the worm phase (index-synchronised) for status reporting.
    void setPositionSource(std::function<double()> source);

    // Generic service configuration API (ServiceConfigManager).
    std::string getConfigJson() const;
    bool applyConfigJson(const std::string& json, std::string& message);

private:
    void populateStatus(astro_mount::PECStatus* status, double axis_deg) const;
    bool saveToJson() const;
    bool loadFromJson();
    void runContinuousMeasurement(double worm_cycle_s, double sample_rate,
                                  int num_harmonics, int duration_cycles);
    double readErrorSample(double elapsed_s, double worm_cycle_s);

    std::unique_ptr<astro_mount::models::PECModel> pec_;
    std::string config_path_;
    std::string data_path_;
    bool enabled_{false};
    double default_worm_cycle_s_{239.0};
    int default_num_harmonics_{8};
    double default_sample_rate_hz_{10.0};
    mutable std::mutex mutex_;

    std::function<double()> error_source_;      // guarded by mutex_
    std::function<double()> position_source_;   // guarded by mutex_
    std::atomic<bool> continuous_measuring_{false};
    std::atomic<bool> continuous_stop_{false};
    std::thread continuous_thread_;
    int measured_cycles_{0};                    // guarded by mutex_
    int total_cycles_{1};                       // guarded by mutex_
    double current_error_arcsec_{0.0};          // guarded by mutex_
    bool apply_correction_{false};              // guarded by mutex_
};

} // namespace astro_pec

#endif // PEC_SERVICE_IMPL_H
