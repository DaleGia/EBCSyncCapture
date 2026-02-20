#include "nanogui/include/nanogui/nanogui.h"

#include <filesystem>

class GUICameraWindow : public nanogui::Window
{
public:
    GUICameraWindow(
        Widget *parent,
        int height,
        int width,
        int positionx,
        int positiony) : Window(parent, "Camera")
    {
        nanogui::Vector2i position(positionx, positiony);
        setFixedHeight(height);
        setFixedWidth(width);
        setPosition(position);

        nanogui::GridLayout *cameraLayout =
            new nanogui::GridLayout(
                nanogui::Orientation::Horizontal,
                2,
                nanogui::Alignment::Middle,
                15,
                5);

        cameraLayout->setColAlignment(
            {nanogui::Alignment::Maximum,
             nanogui::Alignment::Fill});
        cameraLayout->setRowAlignment(
            {nanogui::Alignment::Maximum,
             nanogui::Alignment::Fill});
        cameraLayout->setSpacing(0, 0);
        this->setLayout(cameraLayout);

        new nanogui::Label(this, "Diff On (diff_on):", "sans-bold");
        this->diffOn = new nanogui::IntBox<int>(this);
        this->diffOn->setEditable(true);

        new nanogui::Label(this, "Diff Off (diff_off):", "sans-bold");
        this->diffOff = new nanogui::IntBox<int>(this, 0);
        this->diffOff->setEditable(true);
        
        new nanogui::Label(this, "Bandwidth (fo):", "sans-bold");
        this->bandwidth = new nanogui::IntBox<int>(this, 0);
        this->bandwidth->setEditable(true);

        new nanogui::Label(this, "High Pass Filter (hpf):", "sans-bold");
        this->hpf = new nanogui::IntBox<int>(this, 1);
        this->hpf->setEditable(true);
        
        new nanogui::Label(this, "Refactory Period [uS] (refr):", "sans-bold");
        this->refr = new nanogui::IntBox<int>(this, 0);
            this->refr->setEditable(true);

        new nanogui::Label(this, "Event Rate (hz):", "sans-bold");
        this->eventRate = new nanogui::IntBox<int>(this, 0);
        this->eventRate->setEditable(false);

        new nanogui::Label(this, "Tau (ms):", "sans-bold");
        this->tau = new nanogui::IntBox<int>(this, 100000);
        this->tau->setMinValue(1000);
        this->tau->setMaxValue(1000000000);
        this->tau->setEditable(true);

    };

    nanogui::IntBox<int> *diffOn = nullptr;
    nanogui::IntBox<int> *diffOff = nullptr;
    nanogui::IntBox<int> *refr = nullptr;
    nanogui::IntBox<int> *bandwidth = nullptr;
    nanogui::IntBox<int> *hpf = nullptr;
    nanogui::IntBox<int> *eventRate = nullptr;
    nanogui::IntBox<int> *tau = nullptr;

private:
};
