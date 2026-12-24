// GamePad camera: receives its H.264 video (640x480) through the Barista connection, decodes it with
// Media Foundation and shows it in a normal window, which OBS can also capture.
#pragma once
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <deque>

namespace barista::detail { extern std::atomic<void (*)(const uint8_t*, size_t)> padghostCamera; }

class CameraDecoder
{
public:
    static constexpr int Wide = 640, Tall = 480;
    bool open()
    {
        static constexpr CLSID Decoder{0x62CE7E72, 0x4C71, 0x4D20, {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}}; // CLSID_MSH264DecoderMFT
        ComPtr<IMFAttributes> options;
        ComPtr<IMFMediaType> in;
        if (FAILED(CoCreateInstance(Decoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_mft)))) return false;
        if (SUCCEEDED(m_mft->GetAttributes(&options))) options->SetUINT32(CODECAPI_AVLowLatencyMode, 1);
        if (FAILED(MFCreateMediaType(&in))) return false;
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        MFSetAttributeSize(in.Get(), MF_MT_FRAME_SIZE, Wide, Tall);
        return SUCCEEDED(m_mft->SetInputType(0, in.Get(), 0)) && output() &&
               SUCCEEDED(m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    }
    std::vector<uint8_t> nv12; // the same picture, just as the webcam wants it
    // Returns how many frames came out; the last one stays in "bgra".
    int push(const std::vector<uint8_t>& h264, std::vector<uint8_t>& bgra)
    {
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFSample> sample;
        BYTE* data = nullptr;
        if (FAILED(MFCreateMemoryBuffer(DWORD(h264.size()), &buffer)) || FAILED(buffer->Lock(&data, nullptr, nullptr))) return 0;
        memcpy(data, h264.data(), h264.size());
        buffer->Unlock();
        buffer->SetCurrentLength(DWORD(h264.size()));
        MFCreateSample(&sample);
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(m_time);
        sample->SetSampleDuration(333333);
        m_time += 333333;
        int out = 0;
        HRESULT hr = m_mft->ProcessInput(0, sample.Get(), 0);
        if (hr == MF_E_NOTACCEPTING) { out += pull(bgra); hr = m_mft->ProcessInput(0, sample.Get(), 0); }
        return out + pull(bgra);
    }
private:
    bool output()
    {
        ComPtr<IMFMediaType> type;
        for (DWORD i = 0; SUCCEEDED(m_mft->GetOutputAvailableType(0, i, type.ReleaseAndGetAddressOf())); ++i)
        {
            GUID kind{};
            type->GetGUID(MF_MT_SUBTYPE, &kind);
            if (kind != MFVideoFormat_NV12) continue;
            UINT32 w = Wide, h = Tall;
            MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h);
            m_wide = int(w); m_tall = int(h);
            return SUCCEEDED(m_mft->SetOutputType(0, type.Get(), 0));
        }
        return false;
    }
    int pull(std::vector<uint8_t>& bgra)
    {
        int count = 0;
        for (int tries = 0; tries < 32; ++tries)
        {
            MFT_OUTPUT_STREAM_INFO info{};
            m_mft->GetOutputStreamInfo(0, &info);
            ComPtr<IMFSample> sample;
            if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES))
            {
                ComPtr<IMFMediaBuffer> buffer;
                if (FAILED(MFCreateMemoryBuffer(std::max<DWORD>(info.cbSize, DWORD(m_wide * m_tall * 3 / 2)), &buffer))) return count;
                MFCreateSample(&sample);
                sample->AddBuffer(buffer.Get());
            }
            MFT_OUTPUT_DATA_BUFFER data{0, sample.Get(), 0, nullptr};
            DWORD status = 0;
            const HRESULT hr = m_mft->ProcessOutput(0, 1, &data, &status);
            if (data.pEvents) data.pEvents->Release();
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { if (!output()) return count; continue; }
            if (FAILED(hr)) return count;
            ComPtr<IMFSample> got;
            if (sample) got = sample; else got.Attach(data.pSample);
            ComPtr<IMFMediaBuffer> whole;
            BYTE* pixels = nullptr;
            DWORD size = 0;
            if (!got || FAILED(got->ConvertToContiguousBuffer(&whole)) || FAILED(whole->Lock(&pixels, nullptr, &size))) return count;
            if (m_wide >= Wide && m_tall >= Tall && size >= DWORD(m_wide * m_tall * 3 / 2)) { convert(pixels, bgra); ++count; }
            whole->Unlock();
        }
        return count;
    }
    void convert(const uint8_t* source, std::vector<uint8_t>& bgra)
    {   // BT.601
        bgra.resize(size_t(Wide) * Tall * 4);
        const uint8_t* chroma = source + size_t(m_wide) * m_tall;
        nv12.resize(size_t(Wide) * Tall * 3 / 2);
        for (int y = 0; y < Tall; ++y) memcpy(&nv12[size_t(y) * Wide], source + size_t(y) * m_wide, Wide);
        for (int y = 0; y < Tall / 2; ++y) memcpy(&nv12[size_t(Tall + y) * Wide], chroma + size_t(y) * m_wide, Wide);
        for (int y = 0; y < Tall; ++y)
        {
            const uint8_t *l = source + size_t(y) * m_wide, *c = chroma + size_t(y / 2) * m_wide;
            uint8_t* o = &bgra[size_t(y) * Wide * 4];
            for (int x = 0; x < Wide; ++x, o += 4)
            {
                const int a = 298 * (l[x] - 16) + 128, u = c[x & ~1] - 128, v = c[x | 1] - 128;
                o[0] = uint8_t(std::clamp((a + 516 * u) >> 8, 0, 255));
                o[1] = uint8_t(std::clamp((a - 100 * u - 208 * v) >> 8, 0, 255));
                o[2] = uint8_t(std::clamp((a + 409 * v) >> 8, 0, 255));
                o[3] = 255;
            }
        }
    }
    ComPtr<IMFTransform> m_mft;
    LONGLONG m_time = 0;
    int m_wide = Wide, m_tall = Tall;
};

// Joins the pieces of each frame: 4 bytes with the total, 4 with the offset and the rest is H.264.
class CameraFeed
{
public:
    static void piece(const uint8_t* data, size_t size)
    {
        uint32_t total = 0, at = 0;
        if (size < 9) return;
        memcpy(&total, data, 4);
        memcpy(&at, data + 4, 4);
        std::lock_guard lock(s_lock);
        if (at == 0) s_part.clear();
        if (at != s_part.size() || total > (4u << 20) || at + (size - 8) > total) { s_part.clear(); return; }
        s_part.insert(s_part.end(), data + 8, data + size);
        if (s_part.size() != total) return;
        if (s_ready.size() > 60) s_ready.clear(); // nobody is collecting them
        s_ready.push_back(std::move(s_part));
        s_part.clear();
    }
    static bool next(std::vector<uint8_t>& out)
    {
        std::lock_guard lock(s_lock);
        if (s_ready.empty()) return false;
        out = std::move(s_ready.front());
        s_ready.pop_front();
        return true;
    }
    static void clear() { std::lock_guard lock(s_lock); s_part.clear(); s_ready.clear(); }
private:
    static inline std::mutex s_lock;
    static inline std::vector<uint8_t> s_part;
    static inline std::deque<std::vector<uint8_t>> s_ready;
};
