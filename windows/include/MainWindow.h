// MainWindow.h - Win32 + Direct2D/DirectWrite GUI for 16ch IR Renderer (main window + secondary tool windows).
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <memory>

#include "AppController.h"

namespace ir16 {

class MainWindow {
public:
    explicit MainWindow(std::shared_ptr<AppController> controller);
    ~MainWindow();

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    // Creates and shows the main application window. Returns false on failure.
    bool create(HINSTANCE hInstance, int nCmdShow);

    // Runs the Win32 message loop until quit.
    int runMessageLoop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ir16
