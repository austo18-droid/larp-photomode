// Vice Recorder: an H.264 MP4 written with Windows' Media Foundation (the
// graphics card's encoder when it has one). No other dependency.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace vice::encoder
{
    class Writer
    {
    public:
        virtual ~Writer() = default;
        // One frame: `bgra` top row first, `width * 4` bytes a row.
        virtual bool Write(const std::uint8_t* bgra) = 0;
        virtual bool Finish() = 0;
    };

    // width and height even; bitrate in bits per second.
    std::unique_ptr<Writer> Open(const std::wstring& path, std::uint32_t width, std::uint32_t height, std::uint32_t fps,
        std::uint32_t bitrate, std::string& error);
}
