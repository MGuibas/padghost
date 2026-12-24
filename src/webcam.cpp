// PadghostCamara.dll: the "Padghost" webcam. Windows loads it in its camera service (FrameServer)
// when a program opens the camera. It turns nothing on: it shows what PadghostEngine.exe hands it.
#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <ks.h>
#include <ksproxy.h>
#include <ksmedia.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <nserror.h>
#include <sddl.h>
#include <wrl.h>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include "webcam.hpp"

using namespace Microsoft::WRL;
static std::atomic_long g_alive{0};
struct Alive { Alive() { ++g_alive; } ~Alive() { --g_alive; } };
#define TRY(x) do { const HRESULT hr_ = (x); if (FAILED(hr_)) return hr_; } while (0)

// Only the system, the camera service and users signed in on this PC.
class Link
{
public:
    Link()
    {
        SECURITY_ATTRIBUTES who{sizeof who};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;OW)(A;;GRGW;;;IU)", SDDL_REVISION_1, &who.lpSecurityDescriptor, nullptr)) return;
        m_map = CreateFileMappingW(INVALID_HANDLE_VALUE, &who, PAGE_READWRITE, 0, sizeof(webcam::Shared), webcam::Memory);
        if (m_map) m_view = static_cast<webcam::Shared*>(MapViewOfFile(m_map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(webcam::Shared)));
        m_fresh = CreateEventW(&who, FALSE, FALSE, webcam::Fresh);
        m_clock = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        LocalFree(who.lpSecurityDescriptor);
    }
    ~Link()
    {
        if (m_view) UnmapViewOfFile(m_view);
        if (m_map) CloseHandle(m_map);
        if (m_fresh) CloseHandle(m_fresh);
        if (m_clock) CloseHandle(m_clock);
    }
    // Until there's a new frame or those ms go by (with a fine clock: the normal one moves in 16 ms steps).
    void wait(double ms) const
    {
        LARGE_INTEGER due;
        due.QuadPart = -LONGLONG(ms * 10000);
        if (!m_clock || !SetWaitableTimer(m_clock, &due, 0, nullptr, nullptr, FALSE)) return Sleep(DWORD(ms));
        const HANDLE both[]{m_clock, m_fresh};
        WaitForMultipleObjects(m_fresh ? 2 : 1, both, FALSE, 100);
    }
    void read(uint8_t* out) const { if (m_view) webcam::Read(*m_view, out); else webcam::Black(out); }
private:
    HANDLE m_map = nullptr, m_fresh = nullptr, m_clock = nullptr;
    webcam::Shared* m_view = nullptr;
};

class Stream : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFMediaStream2, IMFMediaStream, IMFMediaEventGenerator>, IKsControl>
{
public:
    ~Stream() { close(); }
    HRESULT init(IMFMediaSource* parent)
    {
        m_parent = parent;
        TRY(MFCreateEventQueue(&m_queue));
        TRY(MFCreateAttributes(&m_attributes, 8));
        describe(m_attributes.Get());
        ComPtr<IMFMediaType> type;
        TRY(MFCreateMediaType(&type));
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
        type->SetUINT32(MF_MT_DEFAULT_STRIDE, webcam::Wide);
        type->SetUINT32(MF_MT_SAMPLE_SIZE, UINT32(webcam::Bytes));
        type->SetUINT32(MF_MT_AVG_BITRATE, UINT32(webcam::Bytes * 8 * webcam::Rate));
        type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
        type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, webcam::Wide, webcam::Tall);
        MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, webcam::Rate, 1);
        MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        TRY(MFCreateStreamDescriptor(0, 1, type.GetAddressOf(), &m_descriptor));
        ComPtr<IMFMediaTypeHandler> handler;
        TRY(m_descriptor->GetMediaTypeHandler(&handler));
        TRY(handler->SetCurrentMediaType(type.Get()));
        describe(m_descriptor.Get());
        m_type = type;
        return S_OK;
    }
    IMFStreamDescriptor* descriptor() const { return m_descriptor.Get(); }
    IMFAttributes* attributes() const { return m_attributes.Get(); }
    void allocator(IUnknown* given) { std::lock_guard lock(m_lock); m_allocator.Reset(); if (given) given->QueryInterface(IID_PPV_ARGS(&m_allocator)); }

    HRESULT start(IMFMediaType* type)
    {
        halt();
        {
            std::lock_guard lock(m_lock);
            if (!m_queue) return MF_E_SHUTDOWN;
            if (!m_allocator) TRY(MFCreateVideoSampleAllocatorEx(IID_PPV_ARGS(&m_allocator)));
            TRY(m_allocator->InitializeSampleAllocator(10, type ? type : m_type.Get()));
            m_running = true;
            m_state = MF_STREAM_STATE_RUNNING;
        }
        m_worker = std::thread([this] { work(); });
        return event(MEStreamStarted);
    }
    HRESULT stop()
    {
        halt();
        {
            std::lock_guard lock(m_lock);
            if (!m_queue) return MF_E_SHUTDOWN;
            m_state = MF_STREAM_STATE_STOPPED;
            if (m_allocator) m_allocator->UninitializeSampleAllocator();
        }
        return event(MEStreamStopped);
    }
    void close()
    {
        halt();
        std::lock_guard lock(m_lock);
        if (m_queue) m_queue->Shutdown();
        m_queue.Reset();
        m_allocator.Reset();
        m_parent = nullptr;
    }

    // IMFMediaEventGenerator
    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** out) override { const auto q = queue(); return q ? q->GetEvent(flags, out) : MF_E_SHUTDOWN; }
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* back, IUnknown* state) override { const auto q = queue(); return q ? q->BeginGetEvent(back, state) : MF_E_SHUTDOWN; }
    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** out) override { const auto q = queue(); return q ? q->EndGetEvent(result, out) : MF_E_SHUTDOWN; }
    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID extra, HRESULT status, const PROPVARIANT* value) override { const auto q = queue(); return q ? q->QueueEventParamVar(type, extra, status, value) : MF_E_SHUTDOWN; }
    // IMFMediaStream
    IFACEMETHODIMP GetMediaSource(IMFMediaSource** out) override
    {
        if (!out) return E_POINTER;
        std::lock_guard lock(m_lock);
        if (!m_parent) return MF_E_SHUTDOWN;
        m_parent->AddRef();
        *out = m_parent;
        return S_OK;
    }
    IFACEMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** out) override { if (!out) return E_POINTER; return m_descriptor.CopyTo(out); }
    IFACEMETHODIMP RequestSample(IUnknown* token) override
    {
        std::lock_guard lock(m_lock);
        if (!m_queue) return MF_E_SHUTDOWN;
        if (!m_running) return MF_E_INVALIDREQUEST;
        m_asked.emplace_back(token);
        return S_OK;
    }
    // IMFMediaStream2
    IFACEMETHODIMP SetStreamState(MF_STREAM_STATE state) override
    {
        if (state == m_state) return S_OK;
        if (state == MF_STREAM_STATE_RUNNING) return start(nullptr);
        if (state == MF_STREAM_STATE_STOPPED) return stop();
        if (state != MF_STREAM_STATE_PAUSED || m_state != MF_STREAM_STATE_RUNNING) return MF_E_INVALID_STATE_TRANSITION;
        halt();
        m_state = state;
        return S_OK;
    }
    IFACEMETHODIMP GetStreamState(MF_STREAM_STATE* out) override { if (!out) return E_POINTER; *out = m_state; return S_OK; }
    // IKsControl
    IFACEMETHODIMP KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    IFACEMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    IFACEMETHODIMP KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }

private:
    static void describe(IMFAttributes* a)
    {
        a->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
        a->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
        a->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
        a->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
    }
    ComPtr<IMFMediaEventQueue> queue() { std::lock_guard lock(m_lock); return m_queue; }
    HRESULT event(MediaEventType type) { return QueueEvent(type, GUID_NULL, S_OK, nullptr); }
    void halt()
    {
        { std::lock_guard lock(m_lock); m_running = false; m_asked.clear(); }
        if (m_worker.joinable()) m_worker.join();
    }
    // One frame every time the engine signals, or every 1/30 s if there's nothing new.
    void work()
    {
        const Link link;
        LONGLONG last = 0;
        while (m_running)
        {
            link.wait(33.3);
            const LONGLONG now = MFGetSystemTime();
            if (now - last < 200000) continue; // two signals very close together
            ComPtr<IUnknown> token;
            ComPtr<IMFVideoSampleAllocator> allocator;
            ComPtr<IMFMediaEventQueue> events;
            {
                std::lock_guard lock(m_lock);
                if (!m_running) return;
                if (m_asked.empty()) continue;
                token = m_asked.front();
                m_asked.pop_front();
                allocator = m_allocator;
                events = m_queue;
            }
            ComPtr<IMFSample> sample;
            if (FAILED(allocator->AllocateSample(&sample)) || FAILED(fill(link, sample.Get())))
            {   // all the frames are in use: the request is kept for the next round
                std::lock_guard lock(m_lock);
                if (m_running) m_asked.push_front(token);
                continue;
            }
            last = now;
            sample->SetSampleTime(MFGetSystemTime());
            sample->SetSampleDuration(10000000 / webcam::Rate);
            if (token) sample->SetUnknown(MFSampleExtension_Token, token.Get());
            events->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
        }
    }
    HRESULT fill(const Link& link, IMFSample* sample)
    {
        link.read(m_image);
        ComPtr<IMFMediaBuffer> buffer;
        TRY(sample->GetBufferByIndex(0, &buffer));
        ComPtr<IMF2DBuffer2> flat;
        if (SUCCEEDED(buffer.As(&flat)))
        {
            BYTE *line = nullptr, *begin = nullptr;
            LONG pitch = 0;
            DWORD size = 0;
            TRY(flat->Lock2DSize(MF2DBuffer_LockFlags_Write, &line, &pitch, &begin, &size));
            const bool fits = pitch >= LONG(webcam::Wide) && size >= DWORD(pitch) * webcam::Tall * 3 / 2;
            if (fits) for (UINT32 y = 0; y < webcam::Tall * 3 / 2; ++y) memcpy(line + size_t(y) * pitch, m_image + size_t(y) * webcam::Wide, webcam::Wide);
            flat->Unlock2D();
            if (!fits) return E_UNEXPECTED;
            DWORD used = 0;
            flat->GetContiguousLength(&used);
            return buffer->SetCurrentLength(used);
        }
        BYTE* data = nullptr;
        DWORD room = 0;
        TRY(buffer->Lock(&data, &room, nullptr));
        if (room >= webcam::Bytes) memcpy(data, m_image, webcam::Bytes);
        buffer->Unlock();
        return room >= webcam::Bytes ? buffer->SetCurrentLength(DWORD(webcam::Bytes)) : E_UNEXPECTED;
    }

    Alive m_count;
    std::mutex m_lock;
    std::thread m_worker;
    std::atomic_bool m_running{false};
    std::atomic<MF_STREAM_STATE> m_state{MF_STREAM_STATE_STOPPED};
    std::deque<ComPtr<IUnknown>> m_asked;
    IMFMediaSource* m_parent = nullptr; // the parent owns us: not counted as a reference
    ComPtr<IMFMediaEventQueue> m_queue;
    ComPtr<IMFAttributes> m_attributes;
    ComPtr<IMFStreamDescriptor> m_descriptor;
    ComPtr<IMFMediaType> m_type;
    ComPtr<IMFVideoSampleAllocator> m_allocator;
    uint8_t m_image[webcam::Bytes]{};
};

class Source : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFMediaSourceEx, IMFMediaSource, IMFMediaEventGenerator>, IMFGetService, IKsControl, IMFSampleAllocatorControl>
{
public:
    ~Source() { Shutdown(); }
    HRESULT init(IMFAttributes* from)
    {
        TRY(MFCreateEventQueue(&m_queue));
        TRY(MFCreateAttributes(&m_attributes, 8));
        if (from) from->CopyAllItems(m_attributes.Get());
        ComPtr<IMFSensorProfileCollection> profiles;
        ComPtr<IMFSensorProfile> profile;
        TRY(MFCreateSensorProfileCollection(&profiles));
        TRY(MFCreateSensorProfile(KSCAMERAPROFILE_Legacy, 0, nullptr, &profile));
        TRY(profile->AddProfileFilter(0, L"((RES==;FRT<=30,1;SUT==))"));
        TRY(profiles->AddProfile(profile.Get()));
        TRY(m_attributes->SetUnknown(MF_DEVICEMFT_SENSORPROFILE_COLLECTION, profiles.Get()));
        m_stream = Make<Stream>();
        if (!m_stream) return E_OUTOFMEMORY;
        TRY(m_stream->init(this));
        IMFStreamDescriptor* list[]{m_stream->descriptor()};
        TRY(MFCreatePresentationDescriptor(1, list, &m_presentation));
        return m_presentation->SelectStream(0);
    }
    // IMFMediaEventGenerator
    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** out) override { const auto q = queue(); return q ? q->GetEvent(flags, out) : MF_E_SHUTDOWN; }
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* back, IUnknown* state) override { const auto q = queue(); return q ? q->BeginGetEvent(back, state) : MF_E_SHUTDOWN; }
    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** out) override { const auto q = queue(); return q ? q->EndGetEvent(result, out) : MF_E_SHUTDOWN; }
    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID extra, HRESULT status, const PROPVARIANT* value) override { const auto q = queue(); return q ? q->QueueEventParamVar(type, extra, status, value) : MF_E_SHUTDOWN; }
    // IMFMediaSource
    IFACEMETHODIMP GetCharacteristics(DWORD* out) override { if (!out) return E_POINTER; *out = MFMEDIASOURCE_IS_LIVE; return queue() ? S_OK : MF_E_SHUTDOWN; }
    IFACEMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        return queue() ? m_presentation->Clone(out) : MF_E_SHUTDOWN;
    }
    IFACEMETHODIMP Start(IMFPresentationDescriptor* wanted, const GUID* format, const PROPVARIANT* position) override
    {
        if (!wanted || !position) return E_INVALIDARG;
        if (format && *format != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;
        std::lock_guard one(m_change);
        const auto q = queue();
        if (!q) return MF_E_SHUTDOWN;
        BOOL selected = FALSE;
        ComPtr<IMFStreamDescriptor> stream;
        TRY(wanted->GetStreamDescriptorByIndex(0, &selected, &stream));
        PROPVARIANT now;
        PropVariantInit(&now);
        now.vt = VT_I8;
        now.hVal.QuadPart = MFGetSystemTime();
        if (selected)
        {
            ComPtr<IMFMediaTypeHandler> handler;
            ComPtr<IMFMediaType> type;
            TRY(stream->GetMediaTypeHandler(&handler));
            TRY(handler->GetCurrentMediaType(&type));
            TRY(m_stream->start(type.Get()));
            ComPtr<IMFMediaStream2> self; // after starting: Windows asks for frames as soon as it knows
            TRY(m_stream.CopyTo(self.GetAddressOf()));
            TRY(q->QueueEventParamUnk(m_known ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK, self.Get()));
            m_known = true;
        }
        return q->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &now);
    }
    IFACEMETHODIMP Stop() override
    {
        std::lock_guard one(m_change);
        const auto q = queue();
        if (!q) return MF_E_SHUTDOWN;
        m_stream->stop();
        return q->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
    }
    IFACEMETHODIMP Pause() override { return MF_E_INVALID_STATE_TRANSITION; }
    IFACEMETHODIMP Shutdown() override
    {
        std::lock_guard one(m_change);
        const auto q = queue();
        if (!q) return MF_E_SHUTDOWN;
        if (m_stream) m_stream->close();
        q->Shutdown();
        std::lock_guard lock(m_lock);
        m_queue.Reset();
        return S_OK;
    }
    // IMFMediaSourceEx
    IFACEMETHODIMP GetSourceAttributes(IMFAttributes** out) override { if (!out) return E_POINTER; return m_attributes.CopyTo(out); }
    IFACEMETHODIMP GetStreamAttributes(DWORD id, IMFAttributes** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        *out = m_stream->attributes();
        (*out)->AddRef();
        return S_OK;
    }
    IFACEMETHODIMP SetD3DManager(IUnknown*) override { return S_OK; } // frames in normal memory
    // IMFGetService, IKsControl
    IFACEMETHODIMP GetService(REFGUID, REFIID, LPVOID* out) override { if (out) *out = nullptr; return MF_E_UNSUPPORTED_SERVICE; }
    IFACEMETHODIMP KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    IFACEMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    IFACEMETHODIMP KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    // IMFSampleAllocatorControl
    IFACEMETHODIMP SetDefaultAllocator(DWORD id, IUnknown* allocator) override { if (id) return MF_E_INVALIDSTREAMNUMBER; m_stream->allocator(allocator); return S_OK; }
    IFACEMETHODIMP GetAllocatorUsage(DWORD id, DWORD* input, MFSampleAllocatorUsage* usage) override
    {
        if (!input || !usage) return E_POINTER;
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        *input = 0;
        *usage = MFSampleAllocatorUsage_UsesProvidedAllocator;
        return S_OK;
    }
private:
    ComPtr<IMFMediaEventQueue> queue() { std::lock_guard lock(m_lock); return m_queue; }
    Alive m_count;
    std::mutex m_lock, m_change;
    bool m_known = false;
    ComPtr<IMFMediaEventQueue> m_queue;
    ComPtr<IMFAttributes> m_attributes;
    ComPtr<IMFPresentationDescriptor> m_presentation;
    ComPtr<Stream> m_stream;
};

// Windows creates this object first, sets its attributes and asks it for the camera.
class Activate : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFActivate, IMFAttributes>>
{
public:
    HRESULT init()
    {
        TRY(MFCreateAttributes(&m_a, 4));
        TRY(m_a->SetUINT32(MF_VIRTUALCAMERA_PROVIDE_ASSOCIATED_CAMERA_SOURCES, 0));
        return m_a->SetGUID(MFT_TRANSFORM_CLSID_Attribute, webcam::Class);
    }
    IFACEMETHODIMP ActivateObject(REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!m_source)
        {
            auto source = Make<Source>();
            if (!source) return E_OUTOFMEMORY;
            TRY(source->init(m_a.Get()));
            m_source = source;
        }
        return m_source.CopyTo(id, out);
    }
    IFACEMETHODIMP ShutdownObject() override { if (m_source) m_source->Shutdown(); m_source.Reset(); return S_OK; }
    IFACEMETHODIMP DetachObject() override { m_source.Reset(); return S_OK; }
    // IMFAttributes
    IFACEMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override { return m_a->GetItem(k, v); }
    IFACEMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return m_a->GetItemType(k, t); }
    IFACEMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return m_a->CompareItem(k, v, r); }
    IFACEMETHODIMP Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE t, BOOL* r) override { return m_a->Compare(o, t, r); }
    IFACEMETHODIMP GetUINT32(REFGUID k, UINT32* v) override { return m_a->GetUINT32(k, v); }
    IFACEMETHODIMP GetUINT64(REFGUID k, UINT64* v) override { return m_a->GetUINT64(k, v); }
    IFACEMETHODIMP GetDouble(REFGUID k, double* v) override { return m_a->GetDouble(k, v); }
    IFACEMETHODIMP GetGUID(REFGUID k, GUID* v) override { return m_a->GetGUID(k, v); }
    IFACEMETHODIMP GetStringLength(REFGUID k, UINT32* n) override { return m_a->GetStringLength(k, n); }
    IFACEMETHODIMP GetString(REFGUID k, LPWSTR v, UINT32 n, UINT32* l) override { return m_a->GetString(k, v, n, l); }
    IFACEMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* v, UINT32* n) override { return m_a->GetAllocatedString(k, v, n); }
    IFACEMETHODIMP GetBlobSize(REFGUID k, UINT32* n) override { return m_a->GetBlobSize(k, n); }
    IFACEMETHODIMP GetBlob(REFGUID k, UINT8* b, UINT32 n, UINT32* l) override { return m_a->GetBlob(k, b, n, l); }
    IFACEMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* n) override { return m_a->GetAllocatedBlob(k, b, n); }
    IFACEMETHODIMP GetUnknown(REFGUID k, REFIID i, LPVOID* v) override { return m_a->GetUnknown(k, i, v); }
    IFACEMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return m_a->SetItem(k, v); }
    IFACEMETHODIMP DeleteItem(REFGUID k) override { return m_a->DeleteItem(k); }
    IFACEMETHODIMP DeleteAllItems() override { return m_a->DeleteAllItems(); }
    IFACEMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return m_a->SetUINT32(k, v); }
    IFACEMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return m_a->SetUINT64(k, v); }
    IFACEMETHODIMP SetDouble(REFGUID k, double v) override { return m_a->SetDouble(k, v); }
    IFACEMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return m_a->SetGUID(k, v); }
    IFACEMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return m_a->SetString(k, v); }
    IFACEMETHODIMP SetBlob(REFGUID k, const UINT8* b, UINT32 n) override { return m_a->SetBlob(k, b, n); }
    IFACEMETHODIMP SetUnknown(REFGUID k, IUnknown* v) override { return m_a->SetUnknown(k, v); }
    IFACEMETHODIMP LockStore() override { return m_a->LockStore(); }
    IFACEMETHODIMP UnlockStore() override { return m_a->UnlockStore(); }
    IFACEMETHODIMP GetCount(UINT32* n) override { return m_a->GetCount(n); }
    IFACEMETHODIMP GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return m_a->GetItemByIndex(i, k, v); }
    IFACEMETHODIMP CopyAllItems(IMFAttributes* o) override { return m_a->CopyAllItems(o); }
private:
    Alive m_count;
    ComPtr<IMFAttributes> m_a;
    ComPtr<Source> m_source;
};

class Factory : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory>
{
public:
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID id, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        auto activate = Make<Activate>();
        if (!activate) return E_OUTOFMEMORY;
        TRY(activate->init());
        return activate.CopyTo(id, out);
    }
    IFACEMETHODIMP LockServer(BOOL on) override { g_alive += on ? 1 : -1; return S_OK; }
};

STDAPI DllGetClassObject(REFCLSID which, REFIID id, void** out)
{
    if (!out) return E_POINTER;
    *out = nullptr;
    if (which != webcam::Class) return CLASS_E_CLASSNOTAVAILABLE;
    auto factory = Make<Factory>();
    return factory ? factory.CopyTo(id, out) : E_OUTOFMEMORY;
}
STDAPI DllCanUnloadNow() { return g_alive == 0 ? S_OK : S_FALSE; }
