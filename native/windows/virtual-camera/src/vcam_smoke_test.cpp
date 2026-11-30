#include "desklens_vcam.h"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <cstdio>
#include <vector>

static void EnumerateOsCameras() {
    ::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    IMFAttributes* attrs = nullptr;
    ::MFCreateAttributes(&attrs, 1);
    attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    HRESULT hr = ::MFEnumDeviceSources(attrs, &devices, &count);
    std::printf("MFEnumDeviceSources hr=0x%08lX count=%u\n", static_cast<unsigned long>(hr), count);
    for (UINT32 i = 0; i < count; ++i) {
        wchar_t* name = nullptr;
        UINT32 len = 0;
        if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len)) && name) {
            std::printf("  Camera[%u]: %ls\n", i, name);
            ::CoTaskMemFree(name);
        }
        devices[i]->Release();
    }
    if (devices) ::CoTaskMemFree(devices);
    if (attrs) attrs->Release();
}

static void TestInProcessActivation() {
    HMODULE mod = ::LoadLibraryW(L"DeskLensVirtualCameraSource.dll");
    if (!mod) { std::printf("InProc: LoadLibrary failed (%lu)\n", ::GetLastError()); return; }
    typedef HRESULT(__stdcall* GetClassObjFn)(REFCLSID, REFIID, void**);
    auto getCls = reinterpret_cast<GetClassObjFn>(::GetProcAddress(mod, "DllGetClassObject"));
    static const GUID clsid = {0xd35c1e45, 0x7a2b, 0x4f11, {0x9c, 0x08, 0x44, 0x45, 0x53, 0x4b, 0x4c, 0x45}};
    IClassFactory* cf = nullptr;
    HRESULT hr = getCls ? getCls(clsid, IID_IClassFactory, reinterpret_cast<void**>(&cf)) : E_FAIL;
    std::printf("InProc: DllGetClassObject hr=0x%08lX\n", static_cast<unsigned long>(hr));
    if (FAILED(hr) || !cf) return;
    IMFActivate* act = nullptr;
    hr = cf->CreateInstance(nullptr, IID_IMFActivate, reinterpret_cast<void**>(&act));
    std::printf("InProc: CreateInstance(IMFActivate) hr=0x%08lX\n", static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr) && act) {
        IMFMediaSourceEx* src = nullptr;
        hr = act->ActivateObject(IID_IMFMediaSourceEx, reinterpret_cast<void**>(&src));
        std::printf("InProc: ActivateObject(IMFMediaSourceEx) hr=0x%08lX\n", static_cast<unsigned long>(hr));
        if (SUCCEEDED(hr) && src) {
            IMFAttributes* sa = nullptr;
            hr = src->GetStreamAttributes(0, &sa);
            GUID cat{};
            if (sa) sa->GetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, &cat);
            std::printf("InProc: GetStreamAttributes hr=0x%08lX category.Data1=0x%08lX\n", static_cast<unsigned long>(hr), cat.Data1);
            if (sa) sa->Release();
            IMFPresentationDescriptor* pd = nullptr;
            hr = src->CreatePresentationDescriptor(&pd);
            PROPVARIANT var; PropVariantInit(&var);
            HRESULT hrStart = pd ? src->Start(pd, nullptr, &var) : E_FAIL;
            std::printf("InProc: CreatePD hr=0x%08lX Start hr=0x%08lX\n", static_cast<unsigned long>(hr), static_cast<unsigned long>(hrStart));
            IMFMediaStream* stream = nullptr;
            for (int i = 0; i < 4; ++i) {
                IMFMediaEvent* ev = nullptr;
                if (FAILED(src->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev)) || !ev) break;
                MediaEventType met = MEUnknown; ev->GetType(&met);
                if (met == MENewStream) {
                    PROPVARIANT v; PropVariantInit(&v);
                    ev->GetValue(&v);
                    if (v.vt == VT_UNKNOWN && v.punkVal) v.punkVal->QueryInterface(IID_PPV_ARGS(&stream));
                    PropVariantClear(&v);
                }
                ev->Release();
            }
            if (stream) {
                hr = stream->RequestSample(nullptr);
                std::printf("InProc: RequestSample hr=0x%08lX\n", static_cast<unsigned long>(hr));
                stream->Release();
            } else {
                std::printf("InProc: MENewStream not received\n");
            }
            if (pd) pd->Release();
            src->Shutdown();
            src->Release();
        }
        act->ShutdownObject();
        act->Release();
    }
    cf->Release();
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ::MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    TestInProcessActivation();

    DeskLensVcamCaps caps{};
    desklens_vcam_probe(&caps);
    std::printf("Virtual Camera probe: mf_api=%u com_registered=%u h264_decoder=%u (%s)\nNote: %s\n",
        caps.mf_api_available, caps.com_source_registered, caps.h264_decoder_available,
        caps.decoder_name, caps.note);

    DeskLensVcamSession* vcam = desklens_vcam_create(1280, 720, 30);
    if (!vcam) {
        std::printf("ERROR: desklens_vcam_create failed\n");
        return 1;
    }

    uint32_t osActive = 0;
    desklens_vcam_start(vcam, &osActive);
    int32_t hr = desklens_vcam_last_hr(vcam);
    std::printf("Virtual Camera session started (os_frame_server_active=%u hr=0x%08X)\n", osActive, static_cast<unsigned int>(hr));

    EnumerateOsCameras();

    std::vector<uint8_t> nv12(1280 * 720 * 3 / 2, 128);
    int32_t rc = desklens_vcam_push_nv12(vcam, nv12.data(), static_cast<uint32_t>(nv12.size()), 1280, 720, 1000);
    std::printf("Published NV12 frame to shared memory rc=%d\n", rc);

    desklens_vcam_stop(vcam);
    desklens_vcam_destroy(vcam);
    return rc > 0 ? 0 : 2;
}
