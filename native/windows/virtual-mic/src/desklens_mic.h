#pragma once

#include <portcls.h>
#include <stdunk.h>
#include <ksdebug.h>
#include <wdmsec.h>

#include "../include/desklens_mic_ioctl.h"

#define DESKLENS_MIC_POOL_TAG 'cMLD'
#define DESKLENS_MIC_WAVE_RENDER_PIN_COUNT 0
#define DESKLENS_MIC_WAVE_CAPTURE_PIN_COUNT 1

struct DeskLensRingBuffer {
    KSPIN_LOCK Lock;
    BYTE Data[DESKLENS_MIC_RING_CAPACITY];
    ULONG ReadPos;
    ULONG WritePos;
    ULONG BufferedBytes;
    ULONG StreamActive;
    ULONGLONG BytesWritten;
    ULONGLONG BytesDroppedOverflow;
    ULONGLONG Underruns;

    void Initialize();
    void Reset();
    ULONG Write(const BYTE* Src, ULONG Length);
    ULONG Read(BYTE* Dst, ULONG Length);
    void Snapshot(DeskLensMicDriverInfo* Info) const;
};

class CMiniportTopologyDeskLens : public IMiniportTopology, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    CMiniportTopologyDeskLens(PUNKNOWN UnknownOuter);
    virtual ~CMiniportTopologyDeskLens();

    STDMETHODIMP Init(
        _In_ PUNKNOWN UnknownAdapter,
        _In_ PRESOURCELIST ResourceList,
        _In_ PPORTTOPOLOGY Port);

    STDMETHODIMP GetDescription(_Out_ PPCFILTER_DESCRIPTOR* OutFilterDescriptor);

    STDMETHODIMP DataRangeIntersection(
        _In_ ULONG PinId,
        _In_ PKSDATARANGE DataRange,
        _In_ PKSDATARANGE MatchingDataRange,
        _In_ ULONG OutputBufferLength,
        _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
        _Out_ PULONG ResultantFormatLength);
};

class CMiniportWaveRTDeskLens;

class CMiniportWaveRTStreamDeskLens : public IMiniportWaveRTStreamNotification, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    CMiniportWaveRTStreamDeskLens(PUNKNOWN UnknownOuter);
    virtual ~CMiniportWaveRTStreamDeskLens();

    NTSTATUS Init(
        _In_ CMiniportWaveRTDeskLens* Miniport,
        _In_ PPORTWAVERTSTREAM PortStream,
        _In_ ULONG Pin,
        _In_ BOOLEAN Capture,
        _In_ PKSDATAFORMAT DataFormat);

    // IMiniportWaveRTStream
    STDMETHODIMP_(NTSTATUS) AllocateAudioBuffer(
        _In_ ULONG RequestedSize,
        _Out_ PMDL* AudioBufferMdl,
        _Out_ ULONG* ActualSize,
        _Out_ ULONG* OffsetFromFirstPage,
        _Out_ MEMORY_CACHING_TYPE* CacheType);

    STDMETHODIMP_(VOID) FreeAudioBuffer(
        _In_opt_ PMDL AudioBufferMdl,
        _In_ ULONG BufferSize);

    STDMETHODIMP_(NTSTATUS) SetState(_In_ KSSTATE State);
    STDMETHODIMP_(NTSTATUS) GetPosition(_Out_ PKSAUDIO_POSITION Position);
    STDMETHODIMP_(NTSTATUS) GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY* HwLatency);
    STDMETHODIMP_(NTSTATUS) GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER* Register);
    STDMETHODIMP_(NTSTATUS) GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER* Register);

    // IMiniportWaveRTStreamNotification
    STDMETHODIMP_(NTSTATUS) AllocateBufferWithNotification(
        _In_ ULONG NotificationCount,
        _In_ ULONG RequestedSize,
        _Out_ PMDL* AudioBufferMdl,
        _Out_ ULONG* ActualSize,
        _Out_ ULONG* OffsetFromFirstPage,
        _Out_ MEMORY_CACHING_TYPE* CacheType);

    STDMETHODIMP_(VOID) FreeBufferWithNotification(
        _In_ PMDL AudioBufferMdl,
        _In_ ULONG BufferSize);

    STDMETHODIMP_(NTSTATUS) RegisterNotificationEvent(_In_ PKEVENT NotificationEvent);
    STDMETHODIMP_(NTSTATUS) UnregisterNotificationEvent(_In_ PKEVENT NotificationEvent);

    void OnTimerTick();

private:
    static KDEFERRED_ROUTINE TimerDpcRoutine;
    void StopTimer();

    CMiniportWaveRTDeskLens* m_Miniport;
    PPORTWAVERTSTREAM m_PortStream;
    PKEVENT m_NotificationEvent;
    PMDL m_BufferMdl;
    PBYTE m_BufferVa;
    ULONG m_BufferSize;
    ULONG m_NotificationCount;
    ULONG m_WriteOffset;
    ULONGLONG m_TotalFramesTransferred;
    KSSTATE m_State;
    KTIMER m_Timer;
    KDPC m_TimerDpc;
    BOOLEAN m_TimerRunning;
};

class CMiniportWaveRTDeskLens : public IMiniportWaveRT, public CUnknown {
public:
    DECLARE_STD_UNKNOWN();
    CMiniportWaveRTDeskLens(PUNKNOWN UnknownOuter);
    virtual ~CMiniportWaveRTDeskLens();

    STDMETHODIMP Init(
        _In_ PUNKNOWN UnknownAdapter,
        _In_ PRESOURCELIST ResourceList,
        _In_ PPORTWAVERT Port);

    STDMETHODIMP GetDescription(_Out_ PPCFILTER_DESCRIPTOR* OutFilterDescriptor);

    STDMETHODIMP DataRangeIntersection(
        _In_ ULONG PinId,
        _In_ PKSDATARANGE DataRange,
        _In_ PKSDATARANGE MatchingDataRange,
        _In_ ULONG OutputBufferLength,
        _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
        _Out_ PULONG ResultantFormatLength);

    STDMETHODIMP NewStream(
        _Out_ PMINIPORTWAVERTSTREAM* OutStream,
        _In_ PPORTWAVERTSTREAM OuterUnknown,
        _In_ ULONG Pin,
        _In_ BOOLEAN Capture,
        _In_ PKSDATAFORMAT DataFormat);

    STDMETHODIMP GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION OutDeviceDescription);
};
