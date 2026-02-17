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
#include "unistd.h"
#include <cstdlib>
#include <thread>
#include "EBCSyncCapture.hpp"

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
    /* START GNSS STUFF */

    /* CONNECT TO CAMERA */

    /* ENABLE CAMERA PPS */

    /* Set the camera name */
    std::string cameraName = ""; /*camera.getName();*/
    this->controlScreen.capture->connectedCamera->setValue(cameraName);


    /* Set what happens when the transmissionButton is pushed */
    this->controlScreen.capture->transmissionButton->setCallback(
        [this]
        {
            /* If we are currently recording, stop recording*/
            if(true == isRecordingEnabled.load())
            {
                this->stopRecording();
            }

            /* If we are currently transmitting, stop transmitting */
            if(true == isTransmissionEnabled.load())
            {
                this->stopTransmission();
            }
            else
            {
                this->startTransmission();
            }

            this->updateGUI();
        });

    /* Set what happens when the recording button is pushed */
    this->controlScreen.capture->recordingButton->setCallback(
        [this]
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
            /* Set the diff on value */

            this->updateGUI();
            return true;
        });

    /* Diff Off Callback*/
    this->controlScreen.cameraWindow->diffOff->setCallback(
        [this](int value)
        {
            /* Set the diff off value */

            this->updateGUI();
            return true;
        });

    /* bandwidth Callback*/
    this->controlScreen.cameraWindow->bandwidth->setCallback(
        [this](int value)
        {
            /* Set the bandwidth value */

            this->updateGUI();
            return true;
        });

    /* hdf Callback*/
    this->controlScreen.cameraWindow->hpf->setCallback(
        [this](int value)
        {
            /* Set the hdf value */

            this->updateGUI();
            return true;
        });

    /* refr Callback*/
    this->controlScreen.cameraWindow->refr->setCallback(
        [this](int value)
        {
            /* Set the refr value */

            this->updateGUI();
            return true;
        });

    /* tau Callback*/
    this->controlScreen.cameraWindow->tau->setCallback(
        [this](int value)
        {
            /* Set the tau value */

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

    this->controlScreen.start();
}

void EBCSyncCapture::stop()
{
    this->exitFlag.store(true);
}   

bool EBCSyncCapture::startTransmission()
{
    bool ret;
    ret = false;

    this->isRecordingEnabled.store(false);
    this->isTransmissionEnabled.store(true);
    /* TBD: Start transmission */

    return ret;
}

bool EBCSyncCapture::stopTransmission()
{
    bool ret;
    ret = false;

    this->isTransmissionEnabled.store(false);
    /* TBD: Stop transmission */

    return ret;
}

bool EBCSyncCapture::startRecording()
{
    bool ret;
    ret = false;

    this->isTransmissionEnabled.store(false);
    this->isRecordingEnabled.store(true);
    /* TBD: Start recording */

    return ret;
}

bool EBCSyncCapture::stopRecording()
{
    bool ret;
    ret = false;

    this->isRecordingEnabled.store(false);
    /* TBD: Stop recording */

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
}


int main(int argc, const char **argv)
{
    EBCSyncCapture EBCSyncCapture;
    EBCSyncCapture.run();
    return 1;
}