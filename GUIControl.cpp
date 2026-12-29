/**
 * @file GUIControl.cpp
 * Copyright (c) 2024 Dale Giancono All rights reserved.
 *
 * @brief
 * TODO add me
 */
/*****************************************************************************/
/*INLCUDES                                                                   */
/*****************************************************************************/
#include "GUIControl.hpp"
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

/**************************s***************************************************/
/*MACROS                                                             */
/*****************************************************************************/

/*****************************************************************************/
/* CLASS DECLARATION                                                                      */
/*****************************************************************************/
GUIControl::GUIControl()
{
    /*
    So what do we want to do? We want to have a welcome screen saying please
    connect camera. Once a camera is connected, that screen closes and a new
    screen pops up with what is the UI for the camera recording. When the
    camera disconnects this screen disapears and the orginal screen appears
    */
    nanogui::init();

    controlScreen =
        new EBCControlScreen(
            Eigen::Vector2i(
                600,
                1005),
            "EBCSyncCapture");

    capture =
        new GUICaptureWindow(
            controlScreen,
            330,
            600,
            0,
            0);

    cameraWindow =
        new GUICameraWindow(controlScreen, 350, 600, 0, 330);

    gnssWindow =
        new GUIGNSSWindow(controlScreen, 325, 600, 0, 680);
    this->capture->setVisible(true);
    this->cameraWindow->setVisible(true);
    this->gnssWindow->setVisible(true);
    controlScreen->setVisible(true);
    controlScreen->performLayout();
}

GUIControl::~GUIControl()
{
    delete controlScreen;
    controlScreen = nullptr;
    nanogui::shutdown();
}

void GUIControl::start(std::chrono::milliseconds autoExit)
{
    if (autoExit.count() < 0)
    {
        throw std::invalid_argument("GUI automatic exit duration cannot be negative");
    }
    std::mutex timerMutex;
    std::condition_variable timerCondition;
    bool mainloopFinished = false;
    std::thread timer;
    if (autoExit.count() > 0)
    {
        timer = std::thread([&]
        {
            std::unique_lock<std::mutex> guard(timerMutex);
            while (!mainloopFinished && !nanogui::active())
            {
                guard.unlock();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                guard.lock();
            }
            if (mainloopFinished)
            {
                return;
            }
            if (!timerCondition.wait_for(guard, autoExit,
                                         [&] { return mainloopFinished; }))
            {
                nanogui::leave();
            }
        });
    }
    nanogui::mainloop();
    {
        std::lock_guard<std::mutex> guard(timerMutex);
        mainloopFinished = true;
    }
    timerCondition.notify_all();
    if (timer.joinable())
    {
        timer.join();
    }
}

void GUIControl::setRefreshCallback(std::function<void()> callback)
{
    controlScreen->setRefreshCallback(std::move(callback));
}
