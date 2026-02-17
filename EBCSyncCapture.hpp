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
#include <mutex>
#include "GUIControl.hpp"

/*****************************************************************************/
/*MACROS                                                             */
/*****************************************************************************/

/*****************************************************************************/
/* CLASS DECLARATION                                                                      */
/*****************************************************************************/
class EBCSyncCapture
{
public:
    EBCSyncCapture();
    ~EBCSyncCapture();

    /**
     * @brief
     *
     */
    void run();

private:
    GUIControl controlScreen;
    std::string cameraName;

    std::atomic<bool> exitFlag = false;
    std::atomic<bool> isTransmissionEnabled = false;
    std::atomic<bool> isRecordingEnabled = false;

    uint64_t receivedPacketsCount = 0;
    uint64_t savedPacketsCount = 0;
    std::string currentRootSavePath;
    std::string currentSavePath;


    int64_t lastGNSSTime = 0;
    double lastLatitude = 0;
    double lastLongitude = 0;
    double lastAltitudeMSL = 0;
    std::mutex gnssMutex;

    void stop(void);

    void updateGUI(void);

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
    bool stopRecording(void);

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
    bool createNewSaveDirectory(std::string directoryName);


    /**
     * @brief
     *
     * @param now
     * @return uint64_t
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
};

#endif // EBCSYNCCAPTURE
