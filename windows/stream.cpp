// Screen streaming PC -> iPad. See stream.h for the overview and PROTOCOL.md "Video" for the wire format.
//
// Pipeline per frame (all on the GPU until the encoded bitstream):
//   Desktop Duplication (one per monitor touching the mapped area)
//     -> composite BGRA texture the size of the mapped area
//     -> D3D11 video processor: scale to the iPad's pixel size + BGRA -> NV12 (BT.709)
//     -> async hardware H.264 encoder MFT (low-latency mode, no B-frames, IDR on demand)
//     -> Annex-B bytes -> TCP
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "stream.h"
#include <ws2tcpip.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <strmif.h>
#include <wrl/client.h>
#include <initguid.h>
#include <codecapi.h>
#include <vector>
#include <string>
#include <algorithm>
#include <cstring>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "oleaut32.lib")

using Microsoft::WRL::ComPtr;

namespace {

enum : uint8_t { V_HELLO = 1, V_FRAME = 3, V_KEYREQ = 4, V_INFO = 5 };

uint64_t qpcUs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return (uint64_t)(c.QuadPart * 1000000.0 / f.QuadPart);
}

bool sendAllV(SOCKET s, const void* p, size_t n) {
    const char* b = (const char*)p;
    while (n) { int k = send(s, b, (int)std::min<size_t>(n, 1 << 20), 0); if (k <= 0) return false; b += k; n -= k; }
    return true;
}
// u32 len (type + payload), u8 type, payload
bool sendMsg(SOCKET s, uint8_t type, const void* hdr, size_t hn, const void* body = nullptr, size_t bn = 0) {
    uint8_t h[5]; uint32_t len = (uint32_t)(1 + hn + bn); memcpy(h, &len, 4); h[4] = type;
    return sendAllV(s, h, 5) && (!hn || sendAllV(s, hdr, hn)) && (!bn || sendAllV(s, body, bn));
}

struct Dup {
    ComPtr<IDXGIOutputDuplication> dup;
    RECT desk{};                 // output rect in virtual desktop coordinates
    bool primed = false;         // got at least one full image
};

struct Pipeline {
    StreamHooks h;
    // capture
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    std::vector<ComPtr<IDXGIOutput1>> outputs;
    std::vector<Dup> dups;
    RECT area{}; int aw = 0, ah = 0;
    ComPtr<ID3D11Texture2D> composite;
    // convert
    ComPtr<ID3D11VideoDevice> vdev; ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> venum; ComPtr<ID3D11VideoProcessor> vproc;
    ComPtr<ID3D11VideoProcessorInputView> vin;
    static const int kPool = 4;
    ComPtr<ID3D11Texture2D> nv12[kPool]; ComPtr<ID3D11VideoProcessorOutputView> vout[kPool];
    int poolNext = 0;
    int ew = 0, eh = 0;
    // encode
    ComPtr<IMFDXGIDeviceManager> mgr; UINT mgrToken = 0;
    ComPtr<IMFTransform> mft; ComPtr<IMFMediaEventGenerator> events; ComPtr<ICodecAPI> codec;
    DWORD inId = 0, outId = 0; bool providesSamples = false; DWORD outSize = 0;
    std::string encoderName;

    void log(const char* m) { h.log("video: %s", m); }
    bool fail(const char* what, HRESULT hr) { h.log("video: %s failed (0x%08lx)", what, (unsigned long)hr); return false; }

    // ------------------------------------------------------------ capture
    bool initDevice(RECT want) {
        ComPtr<IDXGIFactory1> fac; HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&fac)); if (FAILED(hr)) return fail("CreateDXGIFactory1", hr);
        // pick the adapter whose outputs cover most of the mapped area
        ComPtr<IDXGIAdapter1> best; LONG bestCover = -1;
        for (UINT a = 0;; a++) {
            ComPtr<IDXGIAdapter1> ad; if (fac->EnumAdapters1(a, &ad) == DXGI_ERROR_NOT_FOUND) break;
            LONG cover = 0;
            for (UINT o = 0;; o++) {
                ComPtr<IDXGIOutput> out; if (ad->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC d; out->GetDesc(&d); RECT x;
                if (IntersectRect(&x, &d.DesktopCoordinates, &want)) cover += (x.right - x.left) * (x.bottom - x.top);
            }
            if (cover > bestCover) { bestCover = cover; best = ad; }
        }
        if (!best || bestCover <= 0) { log("no monitor covers the mapped area"); return false; }
        D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        hr = D3D11CreateDevice(best.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                               fl, 2, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
        if (FAILED(hr)) return fail("D3D11CreateDevice", hr);
        ComPtr<ID3D10Multithread> mt; if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE); // MF uses the device from its own threads
        DXGI_ADAPTER_DESC1 ad; best->GetDesc1(&ad);
        char name[128]; WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, name, sizeof name, nullptr, nullptr);
        h.log("video: GPU %s", name);
        for (UINT o = 0;; o++) {
            ComPtr<IDXGIOutput> out; if (best->EnumOutputs(o, &out) == DXGI_ERROR_NOT_FOUND) break;
            ComPtr<IDXGIOutput1> o1; if (SUCCEEDED(out.As(&o1))) outputs.push_back(o1);
        }
        return true;
    }

    bool initDups() {
        dups.clear();
        for (auto& o : outputs) {
            DXGI_OUTPUT_DESC d; o->GetDesc(&d); RECT x;
            if (!IntersectRect(&x, &d.DesktopCoordinates, &area)) continue;
            Dup dp; dp.desk = d.DesktopCoordinates;
            HRESULT hr = E_FAIL;
            ComPtr<IDXGIOutput5> o5;
            if (SUCCEEDED(o.As(&o5))) {
                DXGI_FORMAT fmts[] = { DXGI_FORMAT_B8G8R8A8_UNORM }; // HDR desktops get tone-mapped to SDR by the OS
                hr = o5->DuplicateOutput1(dev.Get(), 0, 1, fmts, &dp.dup);
            }
            if (FAILED(hr)) hr = o->DuplicateOutput(dev.Get(), &dp.dup);
            if (FAILED(hr)) { fail("DuplicateOutput", hr); continue; } // e.g. secure desktop: retried later
            DXGI_OUTDUPL_DESC dd; dp.dup->GetDesc(&dd);
            if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) log("rotated monitors are streamed unrotated");
            dups.push_back(std::move(dp));
        }
        return !dups.empty();
    }

    // Copies new desktop images into the composite. waitMs applies to the first duplication only.
    // Returns 1 = image changed, 0 = nothing new, -1 = duplication lost (recreate).
    int capture(UINT waitMs) {
        bool changed = false;
        for (size_t i = 0; i < dups.size(); i++) {
            Dup& d = dups[i];
            DXGI_OUTDUPL_FRAME_INFO fi; ComPtr<IDXGIResource> res;
            HRESULT hr = d.dup->AcquireNextFrame(i == 0 ? waitMs : 0, &fi, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
            if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) return -1;
            if (FAILED(hr)) { fail("AcquireNextFrame", hr); return -1; }
            if (fi.LastPresentTime.QuadPart != 0 || !d.primed) { // pointer-only updates carry no new image
                ComPtr<ID3D11Texture2D> tex; res.As(&tex);
                RECT x; IntersectRect(&x, &d.desk, &area);
                D3D11_BOX box{ (UINT)(x.left - d.desk.left), (UINT)(x.top - d.desk.top), 0, (UINT)(x.right - d.desk.left), (UINT)(x.bottom - d.desk.top), 1 };
                ctx->CopySubresourceRegion(composite.Get(), 0, x.left - area.left, x.top - area.top, 0, tex.Get(), 0, &box);
                d.primed = true; changed = true;
            }
            d.dup->ReleaseFrame();
        }
        return changed ? 1 : 0;
    }

    // ------------------------------------------------------------ convert
    bool initConvert() {
        D3D11_TEXTURE2D_DESC td{}; td.Width = aw; td.Height = ah; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = dev->CreateTexture2D(&td, nullptr, &composite); if (FAILED(hr)) return fail("composite texture", hr);
        float black[4] = { 0, 0, 0, 1 }; ComPtr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(dev->CreateRenderTargetView(composite.Get(), nullptr, &rtv))) ctx->ClearRenderTargetView(rtv.Get(), black); // areas off any monitor stay black

        if (FAILED(hr = dev.As(&vdev)) || FAILED(hr = ctx.As(&vctx))) return fail("video device", hr);
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{}; cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = aw; cd.InputHeight = ah; cd.OutputWidth = ew; cd.OutputHeight = eh;
        cd.InputFrameRate = { 60, 1 }; cd.OutputFrameRate = { 60, 1 }; cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        if (FAILED(hr = vdev->CreateVideoProcessorEnumerator(&cd, &venum))) return fail("video processor enumerator", hr);
        if (FAILED(hr = vdev->CreateVideoProcessor(venum.Get(), 0, &vproc))) return fail("video processor", hr);
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{}; ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(hr = vdev->CreateVideoProcessorInputView(composite.Get(), venum.Get(), &ivd, &vin))) return fail("video input view", hr);
        for (int i = 0; i < kPool; i++) {
            D3D11_TEXTURE2D_DESC nd{}; nd.Width = ew; nd.Height = eh; nd.MipLevels = 1; nd.ArraySize = 1; nd.Format = DXGI_FORMAT_NV12;
            nd.SampleDesc.Count = 1; nd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
            if (FAILED(hr = dev->CreateTexture2D(&nd, nullptr, &nv12[i]))) {
                nd.BindFlags = D3D11_BIND_RENDER_TARGET; // older drivers don't know BIND_VIDEO_ENCODER
                if (FAILED(hr = dev->CreateTexture2D(&nd, nullptr, &nv12[i]))) return fail("NV12 texture", hr);
            }
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{}; ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (FAILED(hr = vdev->CreateVideoProcessorOutputView(nv12[i].Get(), venum.Get(), &ovd, &vout[i]))) return fail("video output view", hr);
        }
        ComPtr<ID3D11VideoContext1> vctx1;
        if (SUCCEEDED(vctx.As(&vctx1))) {
            vctx1->VideoProcessorSetStreamColorSpace1(vproc.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(vproc.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{}, out{}; in.RGB_Range = 0; out.YCbCr_Matrix = 1; out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            vctx->VideoProcessorSetStreamColorSpace(vproc.Get(), 0, &in); vctx->VideoProcessorSetOutputColorSpace(vproc.Get(), &out);
        }
        vctx->VideoProcessorSetStreamAutoProcessingMode(vproc.Get(), 0, FALSE);
        RECT src{ 0, 0, aw, ah }, dst{ 0, 0, ew, eh };
        vctx->VideoProcessorSetStreamSourceRect(vproc.Get(), 0, TRUE, &src);
        vctx->VideoProcessorSetStreamDestRect(vproc.Get(), 0, TRUE, &dst);
        vctx->VideoProcessorSetOutputTargetRect(vproc.Get(), TRUE, &dst);
        return true;
    }

    ID3D11Texture2D* convert() {
        int i = poolNext; poolNext = (poolNext + 1) % kPool;
        D3D11_VIDEO_PROCESSOR_STREAM st{}; st.Enable = TRUE; st.pInputSurface = vin.Get();
        HRESULT hr = vctx->VideoProcessorBlt(vproc.Get(), vout[i].Get(), 0, 1, &st);
        if (FAILED(hr)) { fail("VideoProcessorBlt", hr); return nullptr; }
        return nv12[i].Get();
    }

    // ------------------------------------------------------------ encode
    bool initEncoder(int fps, int kbps) {
        HRESULT hr = MFCreateDXGIDeviceManager(&mgrToken, &mgr); if (FAILED(hr)) return fail("MFCreateDXGIDeviceManager", hr);
        if (FAILED(hr = mgr->ResetDevice(dev.Get(), mgrToken))) return fail("ResetDevice", hr);

        MFT_REGISTER_TYPE_INFO in{ MFMediaType_Video, MFVideoFormat_NV12 }, out{ MFMediaType_Video, MFVideoFormat_H264 };
        IMFActivate** acts = nullptr; UINT32 n = 0;
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, &in, &out, &acts, &n);
        if (FAILED(hr) || n == 0) { log("no hardware H.264 encoder found (needs NVIDIA, AMD or Intel graphics with current drivers)"); CoTaskMemFree(acts); return false; }
        // take the first encoder that accepts our device (multi-GPU systems list one per vendor)
        bool ok = false;
        for (UINT32 i = 0; i < n && !ok; i++) {
            ComPtr<IMFTransform> t;
            if (FAILED(acts[i]->ActivateObject(IID_PPV_ARGS(&t)))) continue;
            ComPtr<IMFAttributes> at; t->GetAttributes(&at);
            if (at) at->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            if (FAILED(t->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)mgr.Get()))) { acts[i]->ShutdownObject(); continue; }
            wchar_t* fn = nullptr; UINT32 fl = 0;
            if (SUCCEEDED(acts[i]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &fn, &fl))) {
                char b[128]; WideCharToMultiByte(CP_UTF8, 0, fn, -1, b, sizeof b, nullptr, nullptr); encoderName = b; CoTaskMemFree(fn);
            }
            mft = t; ok = true;
        }
        for (UINT32 i = 0; i < n; i++) acts[i]->Release();
        CoTaskMemFree(acts);
        if (!ok) { log("no hardware encoder accepted the D3D device"); return false; }
        h.log("video: encoder %s", encoderName.c_str());

        DWORD ni = 0, no = 0;
        if (mft->GetStreamCount(&ni, &no) == S_OK && ni == 1 && no == 1) {
            if (mft->GetStreamIDs(1, &inId, 1, &outId) == E_NOTIMPL) { inId = 0; outId = 0; }
        }
        if (SUCCEEDED(mft.As(&codec))) {
            VARIANT v; VariantInit(&v);
            v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE; codec->SetValue(&CODECAPI_AVLowLatencyMode, &v);
            v.vt = VT_UI4; v.ulVal = eAVEncCommonRateControlMode_CBR; codec->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
            v.vt = VT_UI4; v.ulVal = (ULONG)kbps * 1000; codec->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
            v.vt = VT_UI4; v.ulVal = 0; codec->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);
            v.vt = VT_UI4; v.ulVal = (ULONG)fps * 4; codec->SetValue(&CODECAPI_AVEncMPVGOPSize, &v); // periodic IDR also heals any loss
            v.vt = VT_UI4; v.ulVal = 70; codec->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);
        }
        ComPtr<IMFMediaType> ot; MFCreateMediaType(&ot);
        ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        ot->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)kbps * 1000);
        MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, ew, eh);
        MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ot->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        ot->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        ot->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        ot->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        ot->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        if (FAILED(hr = mft->SetOutputType(outId, ot.Get(), 0))) return fail("encoder SetOutputType", hr);
        ComPtr<IMFMediaType> it; MFCreateMediaType(&it);
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, ew, eh);
        MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, fps, 1);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (FAILED(hr = mft->SetInputType(inId, it.Get(), 0))) return fail("encoder SetInputType", hr);
        MFT_OUTPUT_STREAM_INFO si{}; mft->GetOutputStreamInfo(outId, &si);
        providesSamples = (si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        outSize = std::max<DWORD>(si.cbSize, (DWORD)(ew * eh));
        if (FAILED(hr = mft.As(&events))) return fail("encoder is not async", hr);
        mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    void forceKey() {
        if (!codec) return;
        VARIANT v; VariantInit(&v); v.vt = VT_UI4; v.ulVal = 1; codec->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
    }

    bool feed(ID3D11Texture2D* tex, uint64_t tUs) {
        ComPtr<IMFMediaBuffer> buf; ComPtr<IMFSample> smp;
        HRESULT hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE, &buf); if (FAILED(hr)) return fail("MFCreateDXGISurfaceBuffer", hr);
        ComPtr<IMF2DBuffer> b2; DWORD len = 0;
        if (SUCCEEDED(buf.As(&b2)) && SUCCEEDED(b2->GetContiguousLength(&len))) buf->SetCurrentLength(len);
        MFCreateSample(&smp); smp->AddBuffer(buf.Get());
        smp->SetSampleTime((LONGLONG)tUs * 10); smp->SetSampleDuration(166666);
        hr = mft->ProcessInput(inId, smp.Get(), 0);
        if (FAILED(hr)) return fail("ProcessInput", hr);
        return true;
    }

    // Pulls one encoded frame. Returns false on a fatal error.
    bool drain(std::vector<uint8_t>& outBytes, bool& key, uint64_t& tUs) {
        outBytes.clear(); key = false;
        MFT_OUTPUT_DATA_BUFFER ob{}; ob.dwStreamID = outId;
        ComPtr<IMFSample> own;
        if (!providesSamples) {
            ComPtr<IMFMediaBuffer> b; MFCreateMemoryBuffer(outSize, &b); MFCreateSample(&own); own->AddBuffer(b.Get()); ob.pSample = own.Get();
        }
        DWORD status = 0;
        HRESULT hr = mft->ProcessOutput(0, 1, &ob, &status);
        if (ob.pEvents) ob.pEvents->Release();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { // renegotiate: take the encoder's preferred output type
            ComPtr<IMFMediaType> t; if (SUCCEEDED(mft->GetOutputAvailableType(outId, 0, &t))) mft->SetOutputType(outId, t.Get(), 0);
            return true;
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
        if (FAILED(hr)) return fail("ProcessOutput", hr);
        IMFSample* s = ob.pSample;
        if (!s) return true;
        ComPtr<IMFMediaBuffer> cb;
        if (SUCCEEDED(s->ConvertToContiguousBuffer(&cb))) {
            BYTE* p = nullptr; DWORD n = 0;
            if (SUCCEEDED(cb->Lock(&p, nullptr, &n))) { outBytes.assign(p, p + n); cb->Unlock(); }
        }
        UINT32 clean = 0; key = SUCCEEDED(s->GetUINT32(MFSampleExtension_CleanPoint, &clean)) && clean;
        LONGLONG t = 0; s->GetSampleTime(&t); tUs = (uint64_t)(t / 10);
        if (providesSamples) s->Release();
        return true;
    }

    void shutdown() {
        if (mft) { mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0); mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0); }
        ComPtr<IMFShutdown> sd; if (mft && SUCCEEDED(mft.As(&sd))) sd->Shutdown();
        events.Reset(); codec.Reset(); mft.Reset(); mgr.Reset();
        for (auto& d : dups) d.dup.Reset();
        dups.clear();
    }
};

} // namespace

void VideoStreamer::start(std::function<SOCKET()> connect, const StreamOptions& o, const StreamHooks& h) {
    stop();
    connect_ = std::move(connect); sock_ = INVALID_SOCKET; opt_ = o; hooks_ = h; stop_ = false; done_ = false;
    thread_ = CreateThread(nullptr, 0, threadMain, this, 0, nullptr);
}

void VideoStreamer::stop() {
    if (!thread_) return;
    stop_ = true;
    if (sock_ != INVALID_SOCKET) shutdown(sock_, SD_BOTH); // unblocks a send stuck on a stalled link
    WaitForSingleObject(thread_, 5000);
    CloseHandle(thread_); thread_ = nullptr;
    if (sock_ != INVALID_SOCKET) { closesocket(sock_); sock_ = INVALID_SOCKET; }
    width = 0; height = 0; fps = 0; mbps = 0;
}

DWORD WINAPI VideoStreamer::threadMain(LPVOID p) {
    auto* self = (VideoStreamer*)p;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    self->run();
    MFShutdown();
    CoUninitialize();
    self->done_ = true;
    return 0;
}

void VideoStreamer::run() {
    SOCKET s = INVALID_SOCKET;
    while (!stop_) {
        s = connect_();
        if (s != INVALID_SOCKET) break;
        for (int i = 0; i < 30 && !stop_; i++) Sleep(100);
    }
    if (stop_) { if (s != INVALID_SOCKET) closesocket(s); return; }
    sock_ = s;
    int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
    int sndbuf = 512 * 1024; setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char*)&sndbuf, sizeof sndbuf);

    // the iPad opens with V_HELLO: u16 maxW, u16 maxH (pixels of its drawing area), u8 maxFps
    std::vector<uint8_t> rx; uint64_t deadline = qpcUs() + 3000000;
    int maxW = 0, maxH = 0, maxFps = 60;
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    auto pump = [&]() -> bool { // read whatever arrived; false if the socket closed
        char tmp[512];
        for (;;) {
            int k = recv(s, tmp, sizeof tmp, 0);
            if (k > 0) { rx.insert(rx.end(), tmp, tmp + k); continue; }
            if (k == 0) return false;
            return WSAGetLastError() == WSAEWOULDBLOCK;
        }
    };
    bool keyRequested = true, sizeChanged = false;
    auto parse = [&]() {
        while (rx.size() >= 5) {
            uint32_t len; memcpy(&len, rx.data(), 4);
            if (len < 1 || len > 4096) { rx.clear(); return; }
            if (rx.size() < 4 + len) return;
            uint8_t type = rx[4]; const uint8_t* p = rx.data() + 5;
            if (type == V_HELLO && len >= 6) {
                int w = p[0] | p[1] << 8, hh = p[2] | p[3] << 8;
                if (maxW && (w != maxW || hh != maxH)) sizeChanged = true; // iPad rotated / layout changed
                maxW = w; maxH = hh; maxFps = p[4];
            }
            else if (type == V_KEYREQ) keyRequested = true;
            rx.erase(rx.begin(), rx.begin() + 4 + len);
        }
    };
    while (!maxW && !stop_ && qpcUs() < deadline) { if (!pump()) break; parse(); Sleep(5); }
    if (!maxW) { hooks_.log("video: iPad did not say hello"); return; }
    nb = 0; ioctlsocket(s, FIONBIO, &nb);

    int fpsCap = std::max(10, std::min(opt_.fps, maxFps > 0 ? maxFps : 60));
    while (!stop_) {
        Pipeline P; P.h = hooks_;
        RECT area = hooks_.target();
        P.area = area; P.aw = area.right - area.left; P.ah = area.bottom - area.top;
        if (P.aw < 16 || P.ah < 16) { Sleep(500); continue; }
        // fit the mapped area into the iPad's pixels, never upscale, even sizes for 4:2:0
        double sc = std::min({ 1.0, (double)maxW / P.aw, (double)maxH / P.ah });
        P.ew = std::max(64, (int)(P.aw * sc) & ~1); P.eh = std::max(64, (int)(P.ah * sc) & ~1);
        width = P.ew; height = P.eh;
        if (!P.initDevice(area) || !P.initDups() || !P.initConvert() || !P.initEncoder(fpsCap, opt_.kbps)) {
            P.shutdown();
            for (int i = 0; i < 20 && !stop_; i++) Sleep(100); // e.g. secure desktop up: try again shortly
            continue;
        }
        hardware = true;
        hooks_.log("video: streaming %dx%d -> %dx%d at up to %d fps, %d kbps", P.aw, P.ah, P.ew, P.eh, fpsCap, opt_.kbps);
        { uint8_t info[5] = { (uint8_t)P.ew, (uint8_t)(P.ew >> 8), (uint8_t)P.eh, (uint8_t)(P.eh >> 8), (uint8_t)fpsCap }; sendMsg(s, V_INFO, info, 5); }

        const uint64_t frameUs = 1000000 / fpsCap;
        uint64_t lastInput = 0, statT0 = qpcUs(); int statFrames = 0; uint64_t statBytes = 0;
        int needInput = 0; bool haveImage = false, restart = false, dead = false;
        std::vector<uint8_t> bytes;
        while (!stop_ && !restart && !dead) {
            // input from the iPad (key frame requests) without blocking
            nb = 1; ioctlsocket(s, FIONBIO, &nb); if (!pump()) dead = true; nb = 0; ioctlsocket(s, FIONBIO, &nb); parse();
            RECT now = hooks_.target();
            if (!EqualRect(&now, &area) || sizeChanged) { sizeChanged = false; restart = true; break; }

            // encoder events
            for (;;) {
                ComPtr<IMFMediaEvent> ev;
                HRESULT hr = P.events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
                if (hr == MF_E_NO_EVENTS_AVAILABLE) break;
                if (FAILED(hr)) { P.fail("GetEvent", hr); restart = true; break; }
                MediaEventType t; ev->GetType(&t);
                if (t == METransformNeedInput) needInput++;
                else if (t == METransformHaveOutput) {
                    bool key; uint64_t ts;
                    if (!P.drain(bytes, key, ts)) { restart = true; break; }
                    if (!bytes.empty()) {
                        uint8_t hdr[9]; hdr[0] = key ? 1 : 0; uint64_t cap = ts; memcpy(hdr + 1, &cap, 8);
                        if (!sendMsg(s, V_FRAME, hdr, 9, bytes.data(), bytes.size())) { dead = true; break; }
                        statFrames++; statBytes += bytes.size();
                    }
                }
            }
            if (restart || dead) break;

            // capture + feed when the encoder wants input and the frame interval has passed
            uint64_t t = qpcUs();
            if (needInput > 0 && t - lastInput >= frameUs) {
                int r = P.capture(4);
                if (r < 0) { restart = true; break; }
                if (r > 0) haveImage = true;
                if (haveImage && (r > 0 || keyRequested)) {
                    if (keyRequested) { P.forceKey(); keyRequested = false; }
                    ID3D11Texture2D* nv = P.convert();
                    if (!nv || !P.feed(nv, qpcUs())) { restart = true; break; }
                    needInput--; lastInput = t;
                }
            } else {
                Sleep(1);
            }
            if (t - statT0 > 1000000) {
                double dt = (t - statT0) / 1e6; fps = (float)(statFrames / dt); mbps = (float)(statBytes * 8 / dt / 1e6);
                statT0 = t; statFrames = 0; statBytes = 0;
            }
        }
        P.shutdown();
        if (dead) { hooks_.log("video: connection closed"); break; }
        if (restart && !stop_) { hooks_.log("video: restarting pipeline"); keyRequested = true; Sleep(100); }
    }
    hardware = false;
}
