#pragma once

#include "nanogui/include/nanogui/nanogui.h"
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

class GUICaptureWindow : public nanogui::Window
{
public:
    GUICaptureWindow(
        Widget *parent,
        int height,
        int width,
        int positionx,
        int positiony) : Window(parent, "")
    {
        nanogui::Vector2i position(positionx, positiony);
        setFixedHeight(height);
        setFixedWidth(width);
        setPosition(position);

        this->setLayout(new nanogui::GroupLayout());

        this->connectedCamera = new nanogui::TextBox(this, "No Camera Connected");

        this->transmissionButton = new nanogui::Button(
            this,
            "Start Transmission");
        this->transmissionButton->setBackgroundColor(
            GREEN);

        this->recordingButton = new nanogui::Button(
            this,
            "Start Recording");
        this->recordingButton->setBackgroundColor(
            GREEN);

        this->fileDialogButton = new nanogui::Button(this, "Set save Location");
        this->fileDialogButton->setCallback(
            [&]
            {
                try
                {
                    char buffer[1000]{};
                    std::string selectedPath;
                    FILE *output = popen("zenity --file-selection --directory", "r");
                    if (output == nullptr)
                    {
                        throw std::runtime_error("popen() failed -- could not launch zenity!");
                    }
                    else
                    {
                        while (fgets(buffer, sizeof(buffer), output))
                        {
                            selectedPath += buffer;
                        }
                        const int result = pclose(output);
                        // Cancellation produces no path. Keep the previous
                        // selection intact, including when zenity cannot run.
                        if (result != 0 || selectedPath.empty())
                            return;
                        if (selectedPath.back() == '\n')
                            selectedPath.pop_back();
                        if (!std::filesystem::is_directory(selectedPath))
                        {
                            throw std::runtime_error("Selected path is not a directory");
                        }

                        saveLocation->setValue(selectedPath);
                        saveLocation->setTooltip(selectedPath);
                    }
                }
                catch (const std::exception &e)
                {
                    std::cerr << e.what() << '\n';
                }
            });

        this->saveLocation =
            new nanogui::TextBox(this, "");
        this->saveLocation->setEditable(false);

        this->recordingStatus =
            new nanogui::TextBox(this, "IDLE");
        this->recordingStatus->setEditable(false);
        this->recordingStatus->setFontSize(14);
    };

    void setRecordingStatus(const std::string &status)
    {
        recordingStatus->setValue(status);
        recordingStatus->setTooltip(status);
    }

    nanogui::Button *transmissionButton;
    nanogui::Button *recordingButton;
    nanogui::TextBox *connectedCamera;
    nanogui::TextBox *saveLocation = nullptr;
    nanogui::TextBox *recordingStatus = nullptr;

    const nanogui::Color GREEN = nanogui::Color(50, 255, 50, 100);
    const nanogui::Color RED = nanogui::Color(255, 50, 50, 100);

private:
    nanogui::Button *fileDialogButton = nullptr;
};
