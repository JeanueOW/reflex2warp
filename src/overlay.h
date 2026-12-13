#pragma once
// The add-on's own presentation surface: a borderless, click-through window over the game's client area
// that shows a DirectComposition visual with a composition swap chain. The game keeps presenting its own
// frames underneath; while the overlay is shown, the warped frames on top are what is seen, at the
// display's refresh rate instead of the game's frame rate.
//
// Every call happens on the presenter thread (which owns the window and pumps its messages).
#include "common.h"
#include <d3d12.h>
#include <dcomp.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

namespace r2w {

class Overlay {
public:
    struct Config {
        HWND game = nullptr;                       // the window the game's swap chain presents to
        IDXGIFactory2* factory = nullptr;          // optional; by default a factory of the system's dxgi.dll
        ID3D12CommandQueue* queue = nullptr;       // native queue the overlay presents on
        uint32_t width = 0, height = 0;            // the game's back buffer size
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // the game's back buffer format (typed)
        DXGI_COLOR_SPACE_TYPE color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        UINT latency = 1;                          // frames the presenter may queue ahead of the display (1-3)
    };
    enum Conversion : uint32_t { kNone = 0, kPqToScrgb = 1, kSrgbToScrgb = 2 };

    ~Overlay() { destroy(); }

    // (Re)creates what differs from `c`. False, with a reason, when the overlay cannot be used.
    bool ensure(const Config& c, char* why, size_t why_size);
    // Nothing to create, resize or replace for `c` (otherwise the GPU has to be done with the overlay's buffers first).
    bool matches(const Config& c) const;
    void destroy();
    // Follows the game window (position, size). False while the window cannot be shown (minimised, gone).
    bool track();
    void show(bool visible);
    bool shown() const { return shown_; }
    void pump();  // the presenter thread's window messages

    HANDLE waitable() const { return waitable_; }
    IDXGISwapChain3* swapchain() const { return swapchain_.Get(); }
    ID3D12Resource* current_back_buffer() const;
    DXGI_FORMAT format() const { return format_; }  // of the overlay's swap chain
    Conversion conversion() const { return conversion_; }
    const char* description() const { return description_; }

private:
    bool create_window(HWND game, char* why, size_t why_size);
    bool create_swapchain(const Config& c, DXGI_FORMAT format, bool fallback, char* why, size_t why_size);
    void release_swapchain();
    void get_buffers();

    HWND hwnd_ = nullptr, game_ = nullptr;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> target_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> visual_;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> swapchain_;
    Microsoft::WRL::ComPtr<ID3D12Resource> buffers_[4];
    UINT buffer_count_ = 0;
    HANDLE waitable_ = nullptr;
    UINT latency_ = 0;
    ID3D12CommandQueue* queue_ = nullptr;
    IDXGIFactory2* factory_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    DXGI_FORMAT game_format_ = DXGI_FORMAT_UNKNOWN, format_ = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE game_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    Conversion conversion_ = kNone;
    RECT placed_{};
    float scale_x_ = 1.0f, scale_y_ = 1.0f;
    bool shown_ = false;
    char description_[160] = "";
};

}  // namespace r2w
