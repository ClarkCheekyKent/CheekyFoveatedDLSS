// See screen_text.hpp. Follows HogwartsStartScreen.cpp: a free-threaded frame
// pool, frames of a minimised window skipped, the pool rebuilt when the window
// changes size.
#include "screen_text.hpp"
#include "auto_inject.hpp"
#include <d3d11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "d3d11.lib")

namespace cheeky::companion::screen_text {
namespace {
using namespace winrt::Windows::Graphics::Capture;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;
using winrt::Windows::Graphics::Imaging::SoftwareBitmap;
using winrt::Windows::Media::Ocr::OcrEngine;
constexpr auto pixel_format = DirectXPixelFormat::B8G8R8A8UIntNormalized;

class CaptureReader final : public Reader {
public:
    HWND window{};
    OcrEngine ocr{nullptr};
    IDirect3DDevice device{nullptr};
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession session{nullptr};
    winrt::Windows::Graphics::SizeInt32 size{};

    ~CaptureReader() override {
        try {
            if (session) session.Close();
            if (pool) pool.Close();
        } catch (...) {}
    }
    bool read(std::wstring& words, std::wstring& error) override {
        try {
            auto frame = pool.TryGetNextFrame();
            if (!frame) return false;
            const auto content = frame.ContentSize();
            if (content.Width <= 0 || content.Height <= 0 || IsIconic(window)) { frame.Close(); return false; }
            if (content.Width != size.Width || content.Height != size.Height) {
                frame.Close();
                size = content;
                pool.Recreate(device, pixel_format, 2, size);
                return false;
            }
            const auto limit = OcrEngine::MaxImageDimension();
            if (static_cast<std::uint32_t>(size.Width) > limit || static_cast<std::uint32_t>(size.Height) > limit) {
                frame.Close();
                error = L"The game's window is larger than Windows can read text in (" + std::to_wstring(limit) + L" pixels).";
                return false;
            }
            const auto bitmap = SoftwareBitmap::CreateCopyFromSurfaceAsync(frame.Surface()).get();
            frame.Close();
            words = auto_inject::words(std::wstring_view(ocr.RecognizeAsync(bitmap).get().Text()));
            return true;
        } catch (const winrt::hresult_error& problem) {
            error = L"Could not read the game's window: " + std::wstring(problem.message());
            return false;
        }
    }
};
}

std::unique_ptr<Reader> open(HWND window, std::wstring& error) {
    try {
        if (!GraphicsCaptureSession::IsSupported()) { error = L"Windows Graphics Capture is not available on this PC."; return nullptr; }
        auto reader = std::make_unique<CaptureReader>();
        reader->window = window;
        reader->ocr = OcrEngine::TryCreateFromLanguage(winrt::Windows::Globalization::Language(L"en-US"));
        if (!reader->ocr) { error = L"Windows has no English text recognition. Add English in Settings, Time & language, Language & region."; return nullptr; }
        const auto factory = winrt::get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        winrt::check_hresult(factory->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(), winrt::put_abi(reader->item)));
        winrt::com_ptr<ID3D11Device> native;
        winrt::check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, native.put(), nullptr, nullptr));
        winrt::com_ptr<::IInspectable> inspectable;
        winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(native.as<IDXGIDevice>().get(), inspectable.put()));
        reader->device = inspectable.as<IDirect3DDevice>();
        reader->size = reader->item.Size();
        reader->pool = Direct3D11CaptureFramePool::CreateFreeThreaded(reader->device, pixel_format, 2, reader->size);
        reader->session = reader->pool.CreateCaptureSession(reader->item);
        reader->session.IsCursorCaptureEnabled(false);
        try { reader->session.IsBorderRequired(false); } catch (...) {} // Without it Windows draws a border; not every version lets it go.
        reader->session.StartCapture();
        return reader;
    } catch (const winrt::hresult_error& problem) {
        error = L"Could not watch the game's window: " + std::wstring(problem.message());
        return nullptr;
    }
}
}
