/**
 * @file EBCSyncCapture.c
 * Copyright (c) 2023 Dale Giancono All rights reserved.
 *
 * @brief
 * TODO add me
 */
/*****************************************************************************/
/*INLCUDES                                                                   */
/*****************************************************************************/
#include <metavision/sdk/driver/camera.h>
#include <metavision/sdk/core/algorithms/periodic_frame_generation_algorithm.h>
#include <metavision/sdk/ui/utils/mt_window.h>
#include <metavision/hal/facilities/i_ll_biases.h>
#include <metavision/hal/facilities/i_trigger_in.h>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <string>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include "EBCSyncCapture.hpp"
#include "PPSSync.hpp"
#include "GNSS.hpp"

/*****************************************************************************/
/* Class                                                                      */
/*****************************************************************************/
EBCSyncCapture::EBCSyncCapture()
{
};

EBCSyncCapture::~EBCSyncCapture()
{
    this->stop();
};
void EBCSyncCapture::run()
{
    // GPSD updates only the thread-safe model. NanoGUI widgets are refreshed by
    // EBCControlScreen on the UI thread. A generic GPSD TPV timestamp is not
    // assumed to identify a PPS epoch.
    this->gnss.start();
    this->ppsSync.startSegment(0);
    this->controlScreen.setRefreshCallback([this] { this->updateTimingGUI(); });

    /* CONNECT TO CAMERA */
    // open the first available camera
    this->camera = Metavision::Camera::from_first_available();
    auto *biases = this->camera.get_device().get_facility<Metavision::I_LL_Biases>();
    if (biases == nullptr)
    {
        throw std::runtime_error("camera does not expose the low-level bias facility");
    }

    /* Setup the way to generate the display of the frames */
    auto frame_gen = Metavision::PeriodicFrameGenerationAlgorithm(
        camera.geometry().width(),
        camera.geometry().height(),
        this->accumulationTimeUs, 
        this->fps);
    // 
    camera.cd().add_callback(
    [this, &frame_gen]
    (const Metavision::EventCD *begin, 
    const Metavision::EventCD *end)
    {
        if(true == this->isTransmissionEnabled || true == this->isRecordingEnabled)
        {
            frame_gen.process_events(begin, end);
        }
    });

        // to render the frames, we create a window using the Window class of the UI module
    Metavision::MTWindow window(
        "Metavision SDK Get Started", 
        camera.geometry().width(),
        camera.geometry().height(),
        Metavision::BaseWindow::RenderMode::BGR);

    // we set a callback on the frame generator so that it calls the window object to display the generated frames
    frame_gen.set_output_callback(
        [&window]
        (Metavision::timestamp, cv::Mat &frame)
    { 
        // The MTWindow owns its rendering thread. Event polling is left to the
        // NanoGUI main loop on the application thread.
        window.show_async(frame, false);
    });

    /* ENABLE CAMERA PPS */
    auto *triggerIn = this->camera.get_device().get_facility<Metavision::I_TriggerIn>();
    if (triggerIn == nullptr)
    {
        std::cerr << "Camera does not expose an external trigger input facility" << std::endl;
    }
    else if (!triggerIn->enable(Metavision::I_TriggerIn::Channel::Main))
    {
        std::cerr << "Failed to enable the main external trigger input" << std::endl;
    }
    if (triggerIn != nullptr)
    {
        this->camera.ext_trigger().add_callback(
            [this](const Metavision::EventExtTrigger *begin,
                   const Metavision::EventExtTrigger *end)
        {
            for (const Metavision::EventExtTrigger *ev = begin; ev < end; ++ev)
            {
                if (ev->p == 1)
                {
                    const auto receipt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count();
                    this->ppsSync.observeRisingEdge(ev->t, receipt);
                }
            }
        });
    }


    /* Set the camera name */
    std::string cameraName = camera.get_camera_configuration().serial_number;
    this->controlScreen.capture->connectedCamera->setValue(cameraName);


    /* Set what happens when the transmissionButton is pushed */
    this->controlScreen.capture->transmissionButton->setCallback(
        [this, &frame_gen]
        {
            /* If we are currently recording, stop recording*/
            if(true == isRecordingEnabled.load())
            {
                this->stopRecording();
            }

            /* If we are currently transmitting, stop transmitting */
            if(true == isTransmissionEnabled.load())
            {
                if(false == this->stopTransmission()) 
                {
                    std::cerr << "Failed to stop transmission" << std::endl;
                }
                else
                {
                    std::cout << "Transmission stopped" << std::endl;
                }
                frame_gen.reset();
            }
            else
            {
                if(false == this->startTransmission())
                {
                    std::cerr << "Failed to start transmission" << std::endl;
                }
                else
                {
                    std::cout << "Transmission started" << std::endl;
                }
            }

            this->updateGUI();
        });

        /* Set what happens when the recording button is pushed */
    this->controlScreen.capture->recordingButton->setCallback(
        [this, &frame_gen]
        {
            /* If we are currently Transmitting, stop*/
            if (true == this->isTransmissionEnabled.load())
            {
                this->stopTransmission();
            }

            /* If we are currently transmitting, stop transmitting */
            if(true == isRecordingEnabled.load())
            {
                this->stopRecording();
                frame_gen.reset();
            }
            else
            {
                this->startRecording();
            }

            this->updateGUI();
        });

    /* Diff On Callback*/
    this->controlScreen.cameraWindow->diffOn->setCallback(
        [this, biases](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false == biases->set("bias_diff_on", value))
            {
                std::cerr << "Failed to set bias_diff_on to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* Diff Off Callback*/
    this->controlScreen.cameraWindow->diffOff->setCallback(
        [this, biases](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false == biases->set("bias_diff_off", value))
            {
                std::cerr << "Failed to set bias_diff_off to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* bandwidth Callback*/
    this->controlScreen.cameraWindow->bandwidth->setCallback(
        [this, biases](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false == biases->set("bias_fo", value))
            {
                std::cerr << "Failed to set bias_fo to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* hdf Callback*/
    this->controlScreen.cameraWindow->hpf->setCallback(
        [this, biases](int value)
        {    
            bool ret = true;
            /* Set the diff on value */
            if(false == biases->set("bias_hpf", value))
            {
                std::cerr << "Failed to set bias_hpf to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* refr Callback*/
    this->controlScreen.cameraWindow->refr->setCallback(
        [this, biases](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false == biases->set("bias_refr", value))
            {
                std::cerr << "Failed to set bias_refr to " << value << std::endl;
                ret = false;
            }

            this->updateGUI();
            return ret;
        });

    this->controlScreen.cameraWindow->tau->setValue(this->accumulationTimeUs);

    this->controlScreen.cameraWindow->tau->setCallback(
        [this, &frame_gen](int value)
        {
            this->accumulationTimeUs = value;
            /* Set the tau value */
            frame_gen.set_accumulation_time_us(this->accumulationTimeUs);
            this->updateGUI();
            return true;
        });


    /* Start the GUI*/
    this->controlScreen.start();

    this->exitFlag.store(true);
    this->controlScreen.setRefreshCallback({});
    if (this->isRecordingEnabled.load())
    {
        this->stopRecording();
    }
    if (this->camera.is_running())
    {
        this->camera.stop();
    }
    this->gnss.stop();
}

void EBCSyncCapture::stop()
{
    this->exitFlag.store(true);
}   


bool EBCSyncCapture::startTransmission()
{
    if (!this->camera.is_running() && !this->camera.start())
    {
        this->isTransmissionEnabled.store(false);
        return false;
    }
    this->isTransmissionEnabled.store(true);
    return true;
}

bool EBCSyncCapture::stopTransmission()
{
    bool ret;
    ret = true;

    
    this->isTransmissionEnabled.store(false);

    return ret;
}

bool EBCSyncCapture::startRecording()
{
    this->isTransmissionEnabled.store(false);

    if (!this->camera.is_running() && !this->camera.start())
    {
        std::cerr << "Failed to start camera for recording" << std::endl;
        return false;
    }
    if(false == this->createRecordingDirectory())
    {
        std::cerr << "Failed to create recording directory" << std::endl;
        return false;
    }
    else if(false == this->camera.start_recording(this->currentSaveName))
    {
        std::cerr << "Failed to start recording" << std::endl;
        return false;
    }
    this->isRecordingEnabled.store(true);
    return true;
}

bool EBCSyncCapture::stopRecording()
{
    bool ret;
    ret = true;

    if(false == this->camera.stop_recording(this->currentSaveName))
    {
        std::cerr << "Failed to stop recording" << std::endl;
        ret = false;
    }
    else
    {
        this->isRecordingEnabled.store(false);
        ret = true;
    }

    return ret;
}

void EBCSyncCapture::updateGUI()
{
    if(true == this->isTransmissionEnabled.load())
    {
        this->controlScreen.capture->transmissionButton->setBackgroundColor(
            this->controlScreen.capture->RED);
        this->controlScreen.capture->transmissionButton->setCaption(
            "Stop Transmission");
    }
    else
    {
        this->controlScreen.capture->transmissionButton->setBackgroundColor(
            this->controlScreen.capture->GREEN);
        this->controlScreen.capture->transmissionButton->setCaption(
            "Start Transmission");
    }

    if(true == this->isRecordingEnabled.load())
    {
        this->controlScreen.capture->recordingButton->setBackgroundColor(
            this->controlScreen.capture->RED);
        this->controlScreen.capture->recordingButton->setCaption(
            "Stop Recording");
    }
    else
    {
        this->controlScreen.capture->recordingButton->setBackgroundColor(
            this->controlScreen.capture->GREEN);
        this->controlScreen.capture->recordingButton->setCaption(
            "Start Recording");
    }

    auto *biases = this->camera.get_device().get_facility<Metavision::I_LL_Biases>();
    if (biases != nullptr)
    {
        this->controlScreen.cameraWindow->diffOn->setValue(biases->get("bias_diff_on"));
        this->controlScreen.cameraWindow->diffOff->setValue(biases->get("bias_diff_off"));
        this->controlScreen.cameraWindow->bandwidth->setValue(biases->get("bias_fo"));
        this->controlScreen.cameraWindow->hpf->setValue(biases->get("bias_hpf"));
        this->controlScreen.cameraWindow->refr->setValue(biases->get("bias_refr"));
    }
}

void EBCSyncCapture::updateTimingGUI()
{
    const auto formatUtc = [](std::int64_t utcNanoseconds) {
        const auto seconds = static_cast<time_t>(utcNanoseconds / 1'000'000'000LL);
        const auto nanoseconds = utcNanoseconds % 1'000'000'000LL;
        std::tm utc{};
        char date[32]{};
        gmtime_r(&seconds, &utc);
        std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &utc);
        std::ostringstream stream;
        stream << date << '.' << std::setfill('0') << std::setw(9) << nanoseconds << " Z";
        return stream.str();
    };

    const auto gps = this->gnss.snapshot();
    this->controlScreen.gnssWindow->TimeUTCBox->setValue(
        gps.timeValid ? formatUtc(gps.utcNanoseconds) : "UNAVAILABLE");
    if (gps.positionValid)
    {
        std::ostringstream location;
        location << std::fixed << std::setprecision(7) << gps.latitude << ' ' << gps.longitude;
        this->controlScreen.gnssWindow->LocationBox->setValue(location.str());
    }
    else
    {
        this->controlScreen.gnssWindow->LocationBox->setValue("NO FIX");
    }
    this->controlScreen.gnssWindow->altitudeMSLBox->setValue(
        gps.altitudeValid ? std::to_string(gps.altitudeMSL) : "UNAVAILABLE");

    const auto pps = this->ppsSync.latest();
    this->controlScreen.gnssWindow->PPSJitter->setValue(
        pps.jitterUs ? std::to_string(*pps.jitterUs) : "UNAVAILABLE");
    if (pps.time.utc_ns)
    {
        this->controlScreen.gnssWindow->SystemUTCPPS->setValue(formatUtc(*pps.time.utc_ns));
        const auto seconds = static_cast<time_t>(*pps.time.utc_ns / 1'000'000'000LL);
        std::tm local{};
        char date[64]{};
        localtime_r(&seconds, &local);
        std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S %Z", &local);
        this->controlScreen.gnssWindow->SystemLocalPPS->setValue(date);
    }
    else
    {
        const std::string status = std::string("UNAVAILABLE (") +
                                   std::string(ebc::timing::to_string(pps.time.quality)) + ')';
        this->controlScreen.gnssWindow->SystemUTCPPS->setValue(status);
        this->controlScreen.gnssWindow->SystemLocalPPS->setValue(status);
    }
}

bool EBCSyncCapture::createRecordingDirectory()
{
    this->currentRootSavePath = this->controlScreen.capture->saveLocation->value();

    if(this->currentRootSavePath == "")
    {
        std::cerr << "Please select a save location" << std::endl;
        return false;
    }

    const auto now = std::chrono::system_clock::now();
    const auto now_c = std::chrono::system_clock::to_time_t(now);
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 now.time_since_epoch())
                                 .count() %
                             1'000'000'000LL;
    std::tm utc{};
    gmtime_r(&now_c, &utc);
    std::stringstream filename_stream;
    filename_stream << std::put_time(&utc, "%Y%m%dT%H%M%S") << '.' << std::setfill('0')
                    << std::setw(9) << nanoseconds << 'Z';

    this->currentSavePath = this->currentRootSavePath + "/" + filename_stream.str();
    this->currentSaveName = this->currentSavePath + "/" + filename_stream.str() + ".raw";
    /* Create the images and detections subfolders */
    std::error_code error;
    if (true == std::filesystem::exists(this->currentSavePath, error))
    {
        std::cerr << "Directory already exists: " << this->currentSavePath << std::endl;
        return false;
    }
    else if (error || false == std::filesystem::create_directories(this->currentSavePath, error))
    {
        std::cerr << "Could not create directory " << this->currentSavePath << ": "
                  << error.message() << std::endl;
        return false;
    }

    return true;
}



int main()
{
    try
    {
        EBCSyncCapture application;
        application.run();
        return EXIT_SUCCESS;
    }
    catch (const std::exception &error)
    {
        std::cerr << "EBCSyncCapture failed: " << error.what() << std::endl;
        return EXIT_FAILURE;
    }
}
