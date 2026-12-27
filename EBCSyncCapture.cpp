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
#include <metavision/sdk/ui/utils/window.h>
#include <metavision/sdk/ui/utils/mt_window.h>
#include <metavision/sdk/ui/utils/event_loop.h>
#include <metavision/hal/facilities/i_ll_biases.h>
#include <metavision/hal/facilities/i_trigger_in.h>

#include <unistd.h>
#include <string>
#include <cstdlib>
#include <thread>
#include <fstream>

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
    /* While the GNSS will potentially help keep the computer time in sync, this 
    is really used as a monitoring tool too make sure the PPS is in sync with the system clock, 
    and give the user a visual aid of this */
    /* START GNSS STUFF */
    this->gnss.start(
        [this](
            double latitude,
            double longitude,
            double altitude,
            double timeSeconds,
            double timeNanoseconds,
            void *arg)
        {
            std::string location;
            location = std::to_string(latitude);
            location += " ";
            location += std::to_string(longitude);

            // Convert to a time_t object
            double timeTotal = timeSeconds + timeNanoseconds;
            time_t gnss_unix_timestamp = timeTotal;
            tm *tm_obj_ = gmtime(&gnss_unix_timestamp);
            // Format the time using stringstream
            std::stringstream ss;
            ss << std::put_time(tm_obj_, "%Y-%m-%d %H:%M:%S");

            this->controlScreen.gnssWindow->TimeUTCBox->setValue(ss.str());
            this->controlScreen.gnssWindow->LocationBox->setValue(location);
            this->controlScreen.gnssWindow->altitudeMSLBox->setValue(std::to_string(altitude));

        });


    PPSSync ppsSync;

    /* CONNECT TO CAMERA */
    // open the first available camera
    this->camera = Metavision::Camera::from_first_available();    

    /* Setup the way to generate the display of the frames */
    auto frame_gen = Metavision::PeriodicFrameGenerationAlgorithm(
        camera.geometry().get_width(),
        camera.geometry().get_height(), 
        this->accumulationTimeUs, 
        this->fps);
    // 
    camera.cd().add_callback(
    [this, &ppsSync, &frame_gen]
    (const Metavision::EventCD *begin, 
    const Metavision::EventCD *end)
    {
        if(true == this->isTransmissionEnabled || true == this->isRecordingEnabled)
        {
            frame_gen.process_events(begin, end);
        }
    });

        // to render the frames, we create a window using the Window class of the UI module
    Metavision::Window window(
        "Metavision SDK Get Started", 
        camera.geometry().get_width(), 
        camera.geometry().get_height(),
        Metavision::BaseWindow::RenderMode::BGR);

    // The window 1 will be rendered in a separate thread
    auto renderingThread = std::thread(
        [&window]
        () 
    {
        /* Do this every 30 milliseconds to avoid a high CPU usage */
        Metavision::EventLoop::poll_and_dispatch(30);
    });

    // we set a callback on the frame generator so that it calls the window object to display the generated frames
    frame_gen.set_output_callback(
        [&window]
        (Metavision::timestamp timestamp, cv::Mat &frame) 
    { 
        window.show(frame);
    });

    /* ENABLE CAMERA PPS */
    this->camera.get_device().get_facility<Metavision::I_TriggerIn>()->enable(Metavision::I_TriggerIn::Channel::Main);
    /* Setup the camera trigger input here, and inside of the callback
     Update the ppsSync by calling ppsSync.set(ppsTimestamp).
     Also update the GUI in the same callback using ppsSync.get().
     Then, everytime new packets have arrived for saving, use ppsSync.get()
     to get the pps timestamp values to save with the event data. 
     */
    this->camera.ext_trigger().add_callback(
        [this, &ppsSync]
        (const Metavision::EventExtTrigger *begin, 
        const Metavision::EventExtTrigger *end)
    {
        std::ofstream ofs;
        
        
        /* What do we want to do? We want to report the pps timestamp to ppsSync. We then want to get the assoccisated 
        gnss timestamp and jitter from ppssync. We have to hope that usually there are only two events each time this is
        called.*/
    
        const double MICRO_PER_SEC = 1000000.0;

        if (begin != end)
        {
            for (const Metavision::EventExtTrigger *ev = begin; ev < end; ++ev)
            {
                if (ev->p == 1)
                {
                    ppsSync.set(ev->t);

                    int64_t gnssTimestamp, ppsTimestamp, ppsJitter;
                    ppsSync.get(gnssTimestamp, ppsTimestamp, ppsJitter);

                    // Calculate drift and round to nearest whole second
                    double drift = (static_cast<double>(ev->t) - ppsTimestamp) / MICRO_PER_SEC;
                    int64_t timeTotal = gnssTimestamp + static_cast<int64_t>(std::round(drift));

                    char buffer[64];
                    tm tm_utc, tm_local;
                    time_t t_total = static_cast<time_t>(timeTotal);

                    // Format UTC string
                    gmtime_r(&t_total, &tm_utc);
                    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &tm_utc);
                    this->controlScreen.gnssWindow->SystemUTCPPS->setValue(buffer);

                    // Format Local string
                    localtime_r(&t_total, &tm_local);
                    strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &tm_local);
                    this->controlScreen.gnssWindow->SystemLocalPPS->setValue(buffer);
                    
                    this->controlScreen.gnssWindow->PPSJitter->setValue(std::to_string(ppsJitter));

                    if (!this->currentSavePath.empty())
                    {
                        std::string path = this->currentSavePath + "/trigger.csv";
                        std::ofstream ofs(path, std::ios::app);
                        if (ofs)
                        {
                            ofs << ppsTimestamp << "," << gnssTimestamp << "," << ppsJitter << "\n";
                        }
                        else
                        {
                            std::cerr << "Failed to open trigger file: " << path << std::endl;
                        }
                    }
                    break;
                }
            }
        }
    });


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
        [this](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false ==this->camera.get_facility<Metavision::I_LL_Biases>().set("bias_diff_on", value))
            {
                std::cerr << "Failed to set bias_diff_on to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* Diff Off Callback*/
    this->controlScreen.cameraWindow->diffOff->setCallback(
        [this](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false ==this->camera.get_facility<Metavision::I_LL_Biases>().set("bias_diff_off", value))
            {
                std::cerr << "Failed to set bias_diff_off to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* bandwidth Callback*/
    this->controlScreen.cameraWindow->bandwidth->setCallback(
        [this](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false ==this->camera.get_facility<Metavision::I_LL_Biases>().set("bias_fo", value))
            {
                std::cerr << "Failed to set bias_fo to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* hdf Callback*/
    this->controlScreen.cameraWindow->hpf->setCallback(
        [this](int value)
        {    
            bool ret = true;
            /* Set the diff on value */
            if(false ==this->camera.get_facility<Metavision::I_LL_Biases>().set("bias_hpf", value))
            {
                std::cerr << "Failed to set bias_hpf to " << value << std::endl;
                ret = false;
            }
    
            this->updateGUI();
            return ret;
        });

    /* refr Callback*/
    this->controlScreen.cameraWindow->refr->setCallback(
        [this](int value)
        {
            bool ret = true;
            /* Set the diff on value */
            if(false ==this->camera.get_facility<Metavision::I_LL_Biases>().set("bias_refr", value))
            {
                std::cerr << "Failed to set bias_refr to " << value << std::endl;
                ret = false;
            }

            this->updateGUI();
            return true;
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


    std::thread imageThread(
    [this]
    {

        while (!this->exitFlag.load())
        {
            /* Display image here */


            usleep(this->controlScreen.cameraWindow->tau->value() * 1000);
        }
    });

    /* Start the GUI*/
    this->controlScreen.start();
    
    // Note: we will never get here with a live camera
    //camera.stop();
}

void EBCSyncCapture::stop()
{
    this->exitFlag.store(true);
}   


bool EBCSyncCapture::startTransmission()
{
    bool ret;
    ret = true;

    if(true == this->camera.is_running())
    {
        // Do nothin'
    }
    else if(false == this->camera.start())
    {

        this->isTransmissionEnabled.store(false);
        ret = false;
    }
    
    this->isTransmissionEnabled.store(true);
    return ret;  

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
    bool ret;
    ret = true;

    this->isTransmissionEnabled.store(false);

    if(false == this->createRecordingDirectory())
    {
        std::cerr << "Failed to create recording directory" << std::endl;
        ret = false;
    }
    else if(false == this->camera.start_recording(this->currentSaveName))
    {
        std::cerr << "Failed to start recording" << std::endl;
        ret = false;
    }
    else
    {
        this->isRecordingEnabled.store(true);
        ret = true;
    }

    return ret;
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

    this->controlScreen.cameraWindow->diffOn->setValue(
        this->camera.get_facility<Metavision::I_LL_Biases>().get("bias_diff_on"));
    this->controlScreen.cameraWindow->diffOff->setValue(
        this->camera.get_facility<Metavision::I_LL_Biases>().get("bias_diff_off"));
    this->controlScreen.cameraWindow->bandwidth->setValue(
        this->camera.get_facility<Metavision::I_LL_Biases>().get("bias_fo"));
    this->controlScreen.cameraWindow->hpf->setValue(
        this->camera.get_facility<Metavision::I_LL_Biases>().get("bias_hpf"));
    this->controlScreen.cameraWindow->refr->setValue(
        this->camera.get_facility<Metavision::I_LL_Biases>().get("bias_refr"));
}

bool EBCSyncCapture::createRecordingDirectory()
{
    this->currentRootSavePath = this->controlScreen.capture->saveLocation->value();

    if(this->currentRootSavePath == "")
    {
        std::cerr << "Please select a save location" << std::endl;
        return false;
    }

    // Get current time with milliseconds
    auto now = std::chrono::system_clock::now();
    auto now_c = std::chrono::system_clock::to_time_t(now);
    // Format date and time string (YYYYMMDD_HHMMSS_mmm)
    std::stringstream filename_stream;
    filename_stream << std::put_time(std::localtime(&now_c), "%Y%m%d_%H%M%S");

    this->currentSavePath = this->currentRootSavePath + "/" + filename_stream.str();
    this->currentSaveName = this->currentSavePath + "/" + filename_stream.str() + ".raw";
    /* Create the images and detections subfolders */
    if (true == std::filesystem::exists(this->currentSavePath))
    {
        // Directory already exists...
        std::cerr << "Directory already exists: " << this->currentSavePath << std::endl;
    }
    else if (false == std::filesystem::create_directories(this->currentSavePath))
    {
        std::cerr << "Could not create directory" << this->currentSavePath << std::endl;
        return false;
    }

    return true;
}



int main(int argc, const char **argv)
{
    EBCSyncCapture EBCSyncCapture;
    EBCSyncCapture.run();
    return 1;
}
