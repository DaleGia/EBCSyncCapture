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
    nanogui::init();
    controlScreen = new EBCControlScreen({660, 640}, "EBCSyncCapture");
    auto *root = new nanogui::Window(controlScreen, "Acquisition");
    root->setPosition({0, 0});
    root->setFixedSize({660, 640});
    root->setLayout(new nanogui::GroupLayout(12, 7));
    tabs = new nanogui::TabWidget(root);
    tabs->setFixedSize({632, 500});
    auto *capture_tab = tabs->createTab("Capture");
    auto *timing_tab = tabs->createTab("Timing");
    auto *bias_tab = tabs->createTab("Bias");
    detection = tabs->createTab("Detection");
    performance = tabs->createTab("Performance");
    settings = tabs->createTab("Settings");
    for (auto *tab : {detection, performance, settings})
        tab->setLayout(new nanogui::GroupLayout());

    capture = new GUICaptureWindow(capture_tab, 410, 606, 4, 5);
    gnssWindow = new GUIGNSSWindow(timing_tab, 410, 606, 4, 5);
    cameraWindow = new GUICameraWindow(bias_tab, 440, 606, 4, 5);
    gnssWindow->setTitle("");
    cameraWindow->setTitle("");
    new nanogui::Label(settings, "Preview accumulation (µs)");
    cameraWindow->tau = new nanogui::IntBox<int>(settings, 100000);
    cameraWindow->tau->setMinValue(1000);
    cameraWindow->tau->setMaxValue(1000000000);
    cameraWindow->tau->setEditable(true);
    connectionStatus = new nanogui::Label(root, "Waiting for camera");
    performanceStatus = new nanogui::Label(root, "Waiting for acquisition");
    tabs->setActiveTab(0);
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
    const auto stopTimer = [&] {
        {
            std::lock_guard<std::mutex> guard(timerMutex);
            mainloopFinished = true;
        }
        timerCondition.notify_all();
        if (timer.joinable()) timer.join();
    };
    try {
        nanogui::mainloop();
    } catch (...) {
        stopTimer();
        throw;
    }
    stopTimer();
}

void GUIControl::setRefreshCallback(std::function<void()> callback)
{
    controlScreen->setRefreshCallback(std::move(callback));
}
