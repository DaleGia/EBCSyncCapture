/**
 * @file GUIControl.hpp
 * Copyright (c) 2023 Dale Giancono All rights reserved.
 *
 * @brief
 * TODO add me
 */
/*****************************************************************************/
/*INLCUDES                                                                   */
/*****************************************************************************/
#pragma once

#include "nanogui/include/nanogui/nanogui.h"
#include "GUICameraWindow.hpp"
#include "GUIGNSSWindow.hpp"
#include "GUICaptureWindow.hpp"

#include <chrono>
#include <functional>
#include <utility>

class EBCControlScreen final : public nanogui::Screen
{
public:
    using nanogui::Screen::Screen;

    void setRefreshCallback(std::function<void()> callback)
    {
        refreshCallback = std::move(callback);
    }

    void drawContents() override
    {
        if (refreshCallback)
        {
            refreshCallback();
        }
    }

private:
    std::function<void()> refreshCallback;
};

/**************************s***************************************************/
/*MACROS                                                             */
/*****************************************************************************/

/*****************************************************************************/
/* CLASS DECLARATION                                                                      */
/*****************************************************************************/
class GUIControl
{
public:
    GUIControl();
    ~GUIControl();

    GUIControl(const GUIControl &) = delete;
    GUIControl &operator=(const GUIControl &) = delete;

    EBCControlScreen *controlScreen;
    GUICaptureWindow *capture;
    GUICameraWindow *cameraWindow;
    GUIGNSSWindow *gnssWindow;
    nanogui::TabWidget *tabs;
    nanogui::Widget *detection;
    nanogui::Widget *performance;
    nanogui::Widget *settings;
    nanogui::Label *connectionStatus;
    nanogui::Label *performanceStatus;
    void start(std::chrono::milliseconds autoExit = std::chrono::milliseconds{0});
    void setRefreshCallback(std::function<void()> callback);

private:
};
