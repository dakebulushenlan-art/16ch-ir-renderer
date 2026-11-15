// main.cpp - Windows entry point for 16ch IR Renderer.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <objbase.h>

#include <memory>

#include "AppController.h"
#include "MainWindow.h"

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    auto controller = std::make_shared<ir16::AppController>();
    ir16::MainWindow mainWindow(controller);
    if (!mainWindow.create(hInstance, nCmdShow)) {
        CoUninitialize();
        return 1;
    }

    controller->initialize();
    const int exitCode = mainWindow.runMessageLoop();

    controller->stopHeadTrackingOSC();
    controller->stopRenderedPlayback();
    controller->stopRealtimeRender();
    controller->waitForBackgroundTasks();

    CoUninitialize();
    return exitCode;
}
