#include "main_window.hpp"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shobjidl.h>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    // AppUserModelID for clean taskbar icon grouping
    SetCurrentProcessExplicitAppUserModelID(L"msstore.downloader.app");

    // Initialize COM (required for IFileOpenDialog and SHOpenFolderAndSelectItems)
    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // Initialize Common Controls v6
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icc);

    msstore::MainWindow window(hInstance);
    if (!window.create(nCmdShow)) {
        if (SUCCEEDED(com_hr)) CoUninitialize();
        return 1;
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(window.hwnd(), &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (SUCCEEDED(com_hr)) CoUninitialize();
    return static_cast<int>(msg.wParam);
}
