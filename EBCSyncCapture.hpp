#ifndef EBCSYNCCAPTURE
#define EBCSYNCCAPTURE

/**
 * @file EBCSyncCapture.hpp
 * Copyright (c) 2024 Dale Giancono All rights reserved.
 *
 * @brief
 * TODO add me
 */
/*****************************************************************************/
/*INLCUDES                                                                   */
/*****************************************************************************/
#include <iostream>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <filesystem>
#include <future>
#include "GNSS.hpp"
#include "PPSSync.hpp"
#include "acquisition/lifecycle.hpp"
#include "recording/session.hpp"
#include "recording/session_audit.hpp"
#include "desktop/observation_controls.hpp"
#include <metavision/sdk/driver/camera.h>
#include "recording/raw_async_writer.hpp"
#include "performance/live_snapshot.hpp"
#include "bias/live.hpp"
#include "profiles/application_settings.hpp"

/*****************************************************************************/
/*MACROS                                                             */
/*****************************************************************************/

/*****************************************************************************/
/* CLASS DECLARATION                                                         */
/*****************************************************************************/

class EBCSyncCapture : private ebc::acquisition::Backend
{
public:
    EBCSyncCapture();
    ~EBCSyncCapture();

    /**
     * @brief
     *
     */
    void run(std::chrono::milliseconds autoExit = std::chrono::milliseconds{0},
             bool startPreview = false, bool startDetection = false,
             const std::optional<std::filesystem::path> &scientificOutput =
                 std::nullopt,
             bool continuousHdf5 = false,
             const std::optional<std::filesystem::path> &rawRecordingRoot =
             std::nullopt, std::uintmax_t rawReserveBytes = 1ULL << 30,
             std::chrono::milliseconds rawCycle = std::chrono::milliseconds{0},
             ebc::recording::ObservationMetadata observingMetadata = {},
             std::optional<std::filesystem::path> detectionProfile = std::nullopt,
             int hdf5Compression = 1, ebc::performance::LiveConfig performanceConfig = {},
             ebc::performance::ValidationStalls validationStalls = {},
             std::optional<std::filesystem::path> biasCalibration = std::nullopt,
             ebc::bias::Mode biasMode = ebc::bias::Mode::Manual,
             std::optional<std::filesystem::path> pidLogPath = std::nullopt,
             ebc::profiles::ApplicationSettings settings = {},
             int validationUiDelayMs = 0,
             std::optional<std::filesystem::path> ppsEpochFifo = std::nullopt,
             std::chrono::milliseconds validationHdf5Cycle = std::chrono::milliseconds{0},
             bool validationReconnect = false, bool validationPps = false,
             std::optional<std::chrono::milliseconds> rawGap = std::nullopt,
             ebc::desktop::RunControls run_controls = {},
             const std::optional<std::filesystem::path> &validation_camera_raw = std::nullopt,
             const std::optional<std::filesystem::path> &recovery_audit = std::nullopt);

private:
    // Metavision::Camera cam; // create the camera
    ebc::desktop::ObservationControls controls;
    std::string cameraName;

    std::atomic<bool> exitFlag = false;
    std::atomic<bool> isTransmissionEnabled = false;
    std::atomic<bool> isRecordingEnabled = false;
    std::atomic<bool> rawRecordingFailed = false;

    uint64_t receivedPacketsCount = 0;
    uint64_t savedPacketsCount = 0;
    std::string currentRootSavePath;
    std::string currentSavePath;
    std::string currentSaveName;
    std::unique_ptr<ebc::recording::ObservationSession> recordingSession;
    std::shared_ptr<ebc::recording::ObservationAuditWriter> recordingAudit;
    std::shared_ptr<ebc::recording::RawAsyncWriter> rawWriter;
    std::uint64_t rawPayloadBytes{0};
    std::uint64_t rawWriterGeneration{0};
    std::vector<ebc::acquisition::EventBlockRef> pendingRawBlocks;
    std::size_t pendingRawBytes{0};
    bool pendingRawOverflow{false};
    mutable std::mutex recordingAuditMutex;
    std::chrono::steady_clock::time_point nextDiskSpaceCheck{};
    ebc::recording::EventDigest recordingDigest;
    std::mutex cameraBiasMutex;
    std::mutex cameraFaultMutex;
    std::string cameraFault;
    std::string recordingFailure;
    std::uintmax_t rawReserveBytes{1ULL << 30};
    ebc::recording::ObservationMetadata observingMetadata;
    std::string detectionConfiguration;
    std::string rawInitialDetectionConfiguration;
    std::optional<ebc::recording::ProfileRevision> currentDetectionRevision;
    std::chrono::milliseconds rawCycle{0};
    std::optional<std::chrono::milliseconds> rawGap;
    std::chrono::steady_clock::time_point nextRawCycle{};
    std::future<std::pair<bool, std::string>> recordingCompletion;
    void pollRecordingCompletion(bool wait = false);


    GNSS gnss;
    PPSSync ppsSync;
    Metavision::Camera camera; 
    ebc::acquisition::Lifecycle lifecycle;
    std::string backendFailure;

    uint32_t accumulationTimeUs = 100000;
    uint32_t fps = 10;
    void stop(void);

    void refresh_capture_state(void);
    void poll_observation(void);

    /**
     * @brief
     *
     * @return true
     * @return false
     */
    bool startTransmission(void);

    /**
     * @brief
     *
     */
    bool stopTransmission(void);

        /**
     * @brief
     *
     * @return true
     * @return false
     */
    bool startRecording(void);

    /**
     * @brief
     *
     */
    bool stopRecording(const std::string &completionReason = {}, bool captureQuiesced = false);

    /**
     * @brief Create a New F I T S object
     *
     * @return true
     * @return false
     */
    bool createNewCSV(void);

    /**
     * @brief
     *
     * @return true
     * @return false
     */
    bool enableExternalTriggering(void);

    /**
     * @brief
     *
     * @return true
     * @return false
     */
    bool disableExternalTriggering(void);

    /**
     * @brief
     *
     * @return true
     * @return false
     */
    bool enablePPSEvent(void);

    /**
     * @brief Create a New Save Directory object
     *
     * @param directoryName
     * @return true
     * @return false
     */
    bool createRecordingDirectory(void);


    /**
     * @brief
     *
     * @param now
     * @return uint64_t    // open the first available camera

     */
    static uint64_t systemClockToUTC(std::chrono::system_clock::time_point now);


    /**
     * @brief
     *
     * @param eventName
     * @param value
     * @param arg
     */
    static void cameraPPSCallback(
        int64_t cameraPPSTimestamp,
        int64_t systemPPSTimestamp,
        int64_t cameraPPSJitter,
        int64_t systemPPSJitter,
        void *arg);

    static void previewFunction();

    bool start_stream() override;
    bool stop_stream() override;
    bool start_recording(const std::string &path) override;
    bool stop_recording(const std::string &path) override;
    bool setBiasWithHistory(Metavision::I_LL_Biases &biases,
                            const std::string &name, int value, ebc::bias::LiveController *control);
    void auditBlock(const ebc::acquisition::EventBlockRef &block) noexcept;
    void auditGnss(const GNSSSnapshot &snapshot) noexcept;
    void auditPps(std::int64_t cameraUs, std::int64_t receiptMonotonicNs,
                  const PPSSnapshot &snapshot) noexcept;
    bool closeRecordingAudit(std::string &failure) noexcept;
};

#endif // EBCSYNCCAPTURE
