#include "encoder.h"

#include <Windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <cstring>

namespace vice::encoder
{
    namespace
    {
        template <typename T>
        void Release(T*& p)
        {
            if (p)
                p->Release();
            p = nullptr;
        }

        std::string Hr(const char* what, HRESULT hr)
        {
            char text[96];
            std::snprintf(text, sizeof(text), "%s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
            return text;
        }

        class MfWriter final : public Writer
        {
        public:
            IMFSinkWriter* sink = nullptr;
            DWORD stream = 0;
            std::uint32_t width = 0, height = 0, fps = 30;
            LONGLONG time = 0;
            bool started = false;

            ~MfWriter() override
            {
                Finish();
                if (started)
                    MFShutdown();
            }

            bool Write(const std::uint8_t* bgra) override
            {
                if (!sink)
                    return false;
                const DWORD bytes = width * height * 4;
                IMFMediaBuffer* buffer = nullptr;
                IMFSample* sample = nullptr;
                BYTE* data = nullptr;
                bool ok = SUCCEEDED(MFCreateMemoryBuffer(bytes, &buffer)) && SUCCEEDED(buffer->Lock(&data, nullptr, nullptr));
                if (ok)
                {
                    std::memcpy(data, bgra, bytes);
                    buffer->Unlock();
                    buffer->SetCurrentLength(bytes);
                    const LONGLONG duration = 10'000'000LL / fps;
                    ok = SUCCEEDED(MFCreateSample(&sample)) && SUCCEEDED(sample->AddBuffer(buffer)) &&
                        SUCCEEDED(sample->SetSampleTime(time)) && SUCCEEDED(sample->SetSampleDuration(duration)) &&
                        SUCCEEDED(sink->WriteSample(stream, sample));
                    time += duration;
                }
                Release(sample);
                Release(buffer);
                return ok;
            }

            bool Finish() override
            {
                if (!sink)
                    return true;
                const bool ok = SUCCEEDED(sink->Finalize());
                Release(sink);
                return ok;
            }
        };
    }

    std::unique_ptr<Writer> Open(const std::wstring& path, std::uint32_t width, std::uint32_t height, std::uint32_t fps,
        std::uint32_t bitrate, std::string& error)
    {
        auto w = std::make_unique<MfWriter>();
        w->width = width;
        w->height = height;
        w->fps = fps;
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr))
        {
            error = Hr("MFStartup", hr);
            return nullptr;
        }
        w->started = true;
        IMFAttributes* attributes = nullptr;
        MFCreateAttributes(&attributes, 2);
        attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attributes, &w->sink);
        Release(attributes);
        if (FAILED(hr))
        {
            error = Hr("Creating the video file", hr);
            return nullptr;
        }
        IMFMediaType* out = nullptr;
        IMFMediaType* in = nullptr;
        MFCreateMediaType(&out);
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out->SetUINT32(MF_MT_MPEG2_PROFILE, 100); // High
        MFSetAttributeSize(out, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(out, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = w->sink->AddStream(out, &w->stream);
        if (SUCCEEDED(hr))
        {
            MFCreateMediaType(&in);
            in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            in->SetUINT32(MF_MT_DEFAULT_STRIDE, width * 4); // top row first
            MFSetAttributeSize(in, MF_MT_FRAME_SIZE, width, height);
            MFSetAttributeRatio(in, MF_MT_FRAME_RATE, fps, 1);
            MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            hr = w->sink->SetInputMediaType(w->stream, in, nullptr);
            if (FAILED(hr))
                error = Hr("The H.264 encoder at this size", hr);
        }
        else
            error = Hr("The H.264 stream", hr);
        Release(in);
        Release(out);
        if (FAILED(hr))
            return nullptr;
        hr = w->sink->BeginWriting();
        if (FAILED(hr))
        {
            error = Hr("Starting the video", hr);
            return nullptr;
        }
        return w;
    }
}
