#pragma once
#include <windows.h>
#include <string>
#include <vector>
struct WindowEventSink
{
    virtual bool HandleMessage(HWND, UINT, WPARAM, LPARAM) = 0;

  protected:
    ~WindowEventSink() = default;
};
struct WindowInteractionState
{
    bool keys[256] = {};
    float mouseDx = 0, mouseDy = 0;
    std::vector<std::string> droppedFiles;
    unsigned resizeWidth = 0, resizeHeight = 0;
    void EndFrame()
    {
        mouseDx = mouseDy = 0;
        droppedFiles.clear();
        resizeWidth = resizeHeight = 0;
    }
};

class Window
{
  public:
    Window(unsigned width, unsigned height);
    ~Window();
    void Show();
    void SetClientSize(unsigned width, unsigned height);
    bool Pump();
    const WindowInteractionState &Interaction() const { return windowInteraction; }
    void EndFrame() { windowInteraction.EndFrame(); }
    HWND Handle() const { return handle_; }
    void SetEventSink(WindowEventSink *sink) { eventSink_ = sink; }
    bool Fullscreen() const { return fullscreen_; }
    bool FixedSize() const { return fixedSize_; }
    void LockSize() { fixedSize_ = true; }
    void RequestFullscreen(bool enabled)
    {
        if (!fixedSize_)
            requestedFullscreen_ = enabled;
    }
    void ApplyFullscreen();
    WindowInteractionState windowInteraction;

  private:
    static LRESULT CALLBACK Procedure(HWND, UINT, WPARAM, LPARAM);
    HWND handle_ = nullptr;
    WindowEventSink *eventSink_ = nullptr;
    WINDOWPLACEMENT placement_{sizeof(WINDOWPLACEMENT)};
    LONG_PTR windowStyle_ = 0;
    bool fullscreen_ = false, requestedFullscreen_ = false, fixedSize_ = false;
    bool rotating_ = false;
    int lastX_ = 0, lastY_ = 0;
};

#include <windowsx.h>
#include <shellapi.h>
#include <stdexcept>
inline Window::Window(unsigned width, unsigned height)
{
    WNDCLASSW wc = {};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = Procedure;
    wc.lpszClassName = L"RendererWindow";
    RegisterClassW(&wc);
    RECT rc = {0, 0, (LONG)width, (LONG)height};
    if (!AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE))
        throw std::runtime_error("Cannot size the render window");
    handle_ =
        CreateWindowExW(0, wc.lpszClassName, L"D3D12 Renderer", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                        rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, this);
    if (!handle_)
        throw std::runtime_error("Window creation failed");
    DragAcceptFiles(handle_, TRUE);
}
inline void Window::Show()
{
    // The first ShowWindow may inherit the launcher's hidden or maximized state.
    ShowWindow(handle_, SW_SHOW);
    if (!IsWindowVisible(handle_) || IsIconic(handle_) || IsZoomed(handle_))
        ShowWindow(handle_, SW_SHOWNORMAL);
}
inline void Window::SetClientSize(unsigned width, unsigned height)
{
    RECT client{}, outer{};
    if (!GetClientRect(handle_, &client) || !GetWindowRect(handle_, &outer) ||
        !SetWindowPos(handle_, nullptr, 0, 0, outer.right - outer.left + int(width) - client.right,
                      outer.bottom - outer.top + int(height) - client.bottom, SWP_NOZORDER | SWP_NOACTIVATE) ||
        !GetClientRect(handle_, &client) || client.right != LONG(width) || client.bottom != LONG(height))
        throw std::runtime_error("Cannot set native render client size");
}
inline Window::~Window()
{
    if (IsWindow(handle_))
        DestroyWindow(handle_);
}
inline void Window::ApplyFullscreen()
{
    if (requestedFullscreen_ == fullscreen_)
        return;
    constexpr UINT flags = SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_NOACTIVATE;
    if (requestedFullscreen_)
    {
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (!GetMonitorInfoW(MonitorFromWindow(handle_, MONITOR_DEFAULTTONEAREST), &monitor) ||
            !GetWindowPlacement(handle_, &placement_))
        {
            requestedFullscreen_ = false;
            return;
        }
        windowStyle_ = GetWindowLongPtrW(handle_, GWL_STYLE) & ~(WS_MAXIMIZE | WS_MINIMIZE);
        if (IsZoomed(handle_))
            ShowWindow(handle_, SW_RESTORE);
        SetWindowLongPtrW(handle_, GWL_STYLE, (windowStyle_ & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        const RECT &r = monitor.rcMonitor;
        fullscreen_ = SetWindowPos(handle_, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, flags) &&
                      !(GetWindowLongPtrW(handle_, GWL_STYLE) & WS_CAPTION);
        if (fullscreen_)
            return;
    }
    SetWindowLongPtrW(handle_, GWL_STYLE, windowStyle_);
    SetWindowPlacement(handle_, &placement_);
    SetWindowPos(handle_, nullptr, 0, 0, 0, 0, flags | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    requestedFullscreen_ = fullscreen_ = false;
}
inline bool Window::Pump()
{
    // Apply panel requests before consuming WM_SIZE. EndFrame clears the previous frame's resize.
    ApplyFullscreen();
    MSG msg = {};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT)
            return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}
inline LRESULT CALLBACK Window::Procedure(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    Window *self = reinterpret_cast<Window *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE)
    {
        self = static_cast<Window *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
        return DefWindowProcW(hwnd, message, w, l);
    if (self->eventSink_ && self->eventSink_->HandleMessage(hwnd, message, w, l) &&
        !(self->rotating_ && (message == WM_MOUSEMOVE || message == WM_RBUTTONUP)))
        return 0;
    switch (message)
    {
    case WM_GETMINMAXINFO:
        // The render window may extend beyond the monitor at native 1440p/4K.
        reinterpret_cast<MINMAXINFO *>(l)->ptMaxTrackSize = {32767, 32767};
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_SIZE:
        if (w != SIZE_MINIMIZED)
        {
            self->windowInteraction.resizeWidth = LOWORD(l);
            self->windowInteraction.resizeHeight = HIWORD(l);
        }
        return 0;
    case WM_KILLFOCUS:
        for (bool &key : self->windowInteraction.keys)
            key = false;
        self->rotating_ = false;
        return 0;
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        if (w == VK_F10)
            return 0;
        break;
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (w < 256)
            self->windowInteraction.keys[w] = message == WM_KEYDOWN;
        return 0;
    case WM_RBUTTONDOWN:
        self->rotating_ = true;
        self->lastX_ = GET_X_LPARAM(l);
        self->lastY_ = GET_Y_LPARAM(l);
        SetCapture(hwnd);
        return 0;
    case WM_RBUTTONUP:
        if (self->rotating_)
        {
            self->rotating_ = false;
            ReleaseCapture();
        }
        return 0;
    case WM_MOUSEMOVE:
    {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
        if (self->rotating_)
        {
            self->windowInteraction.mouseDx += float(x - self->lastX_);
            self->windowInteraction.mouseDy += float(y - self->lastY_);
        }
        self->lastX_ = x;
        self->lastY_ = y;
        return 0;
    }
    case WM_DROPFILES:
    {
        HDROP drop = reinterpret_cast<HDROP>(w);
        const UINT count = DragQueryFileW(drop, 0xffffffff, nullptr, 0);
        for (UINT i = 0; i < count; ++i)
        {
            std::wstring path(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
            DragQueryFileW(drop, i, path.data(), (UINT)path.size());
            int n = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string utf8(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, utf8.data(), n, nullptr, nullptr);
            utf8.pop_back();
            self->windowInteraction.droppedFiles.push_back(std::move(utf8));
        }
        DragFinish(drop);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, message, w, l);
}
