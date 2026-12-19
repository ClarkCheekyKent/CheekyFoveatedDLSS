#pragma once
// Reads the words in a game's window: Windows Graphics Capture for its picture,
// Windows' own OCR (English) for the text. Kept apart from the rest of the
// Companion, which does not use C++/WinRT. Use it on a thread in the
// multithreaded apartment.
#include <windows.h>
#include <memory>
#include <string>

namespace cheeky::companion::screen_text {
class Reader {
public:
    virtual ~Reader() = default;
    // The window's words as auto_inject::words() makes them. False while no
    // picture is available, as when the window is minimised; `error` then says
    // why if it will not get better.
    virtual bool read(std::wstring& words, std::wstring& error) = 0;
};
// Null, with the reason, when capture or OCR is not available.
std::unique_ptr<Reader> open(HWND window, std::wstring& error);
}
