#include "desklens_mic.h"

#include <ksmedia.h>

// Global shared ring buffer feeding the active WaveRT capture pin from \\.\DeskLensMic.
static DeskLensRingBuffer g_RingBuffer;
static PDEVICE_OBJECT g_ControlDevice = nullptr;
static PDRIVER_DISPATCH g_PortClsCreate = nullptr;
static PDRIVER_DISPATCH g_PortClsClose = nullptr;
static PDRIVER_DISPATCH g_PortClsDeviceControl = nullptr;
static PDRIVER_UNLOAD g_PortClsUnload = nullptr;

// {7A4F4F90-B0CC-4B37-8D93-2E0B6AE03F21}
DEFINE_GUID(KSCATEGORY_DESKLENS_MIC_PIN,
    0x7a4f4f90, 0xb0cc, 0x4b37, 0x8d, 0x93, 0x2e, 0x0b, 0x6a, 0xe0, 0x3f, 0x21);

// {D1E4F9D2-5C8C-4B21-A48B-9F7E41253001}
DEFINE_GUID(DESKLENS_MIC_CTRL_CLASS_GUID,
    0xd1e4f9d2, 0x5c8c, 0x4b21, 0xa4, 0x8b, 0x9f, 0x7e, 0x41, 0x25, 0x30, 0x01);

// ============================================================================
// Ring Buffer Implementation
// ============================================================================

void DeskLensRingBuffer::Initialize() {
    KeInitializeSpinLock(&Lock);
    RtlZeroMemory(Data, sizeof(Data));
    ReadPos = 0;
    WritePos = 0;
    BufferedBytes = 0;
    StreamActive = 0;
    BytesWritten = 0;
    BytesDroppedOverflow = 0;
    Underruns = 0;
}

void DeskLensRingBuffer::Reset() {
    KIRQL oldIrql;
    KeAcquireSpinLock(&Lock, &oldIrql);
    ReadPos = 0;
    WritePos = 0;
    BufferedBytes = 0;
    RtlZeroMemory(Data, sizeof(Data));
    KeReleaseSpinLock(&Lock, oldIrql);
}

ULONG DeskLensRingBuffer::Write(const BYTE* Src, ULONG Length) {
    if (!Src || Length == 0) {
        return 0;
    }

    // Ignore unaligned odd byte so sample framing stays intact.
    Length &= ~1u;
    if (Length == 0) {
        return 0;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&Lock, &oldIrql);

    // If incoming chunk exceeds entire ring capacity, keep only its trailing capacity bytes.
    if (Length > DESKLENS_MIC_RING_CAPACITY) {
        ULONG skip = Length - DESKLENS_MIC_RING_CAPACITY;
        Src += skip;
        Length = DESKLENS_MIC_RING_CAPACITY;
        BytesDroppedOverflow += skip;
    }

    // Bound buffered latency so DeskLens mobile audio stays responsive (~80 ms max queue).
    if (BufferedBytes + Length > DESKLENS_MIC_MAX_LATENCY_BYTES) {
        ULONG excess = (BufferedBytes + Length) - DESKLENS_MIC_MAX_LATENCY_BYTES;
        if (excess > BufferedBytes) {
            excess = BufferedBytes;
        }
        excess &= ~1u;
        ReadPos = (ReadPos + excess) % DESKLENS_MIC_RING_CAPACITY;
        BufferedBytes -= excess;
        BytesDroppedOverflow += excess;
    }

    ULONG firstPart = DESKLENS_MIC_RING_CAPACITY - WritePos;
    if (firstPart > Length) {
        firstPart = Length;
    }
    RtlCopyMemory(Data + WritePos, Src, firstPart);
    if (Length > firstPart) {
        RtlCopyMemory(Data, Src + firstPart, Length - firstPart);
    }

    WritePos = (WritePos + Length) % DESKLENS_MIC_RING_CAPACITY;
    BufferedBytes += Length;
    BytesWritten += Length;

    KeReleaseSpinLock(&Lock, oldIrql);
    return Length;
}

ULONG DeskLensRingBuffer::Read(BYTE* Dst, ULONG Length) {
    if (!Dst || Length == 0) {
        return 0;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&Lock, &oldIrql);

    ULONG toRead = (Length <= BufferedBytes) ? Length : BufferedBytes;
    if (toRead > 0) {
        ULONG firstPart = DESKLENS_MIC_RING_CAPACITY - ReadPos;
        if (firstPart > toRead) {
            firstPart = toRead;
        }
        RtlCopyMemory(Dst, Data + ReadPos, firstPart);
        if (toRead > firstPart) {
            RtlCopyMemory(Dst + firstPart, Data, toRead - firstPart);
        }
        ReadPos = (ReadPos + toRead) % DESKLENS_MIC_RING_CAPACITY;
        BufferedBytes -= toRead;
    }

    if (toRead < Length) {
        RtlZeroMemory(Dst + toRead, Length - toRead);
        if (StreamActive) {
            Underruns++;
        }
    }

    KeReleaseSpinLock(&Lock, oldIrql);
    return toRead;
}

void DeskLensRingBuffer::Snapshot(DeskLensMicDriverInfo* Info) const {
    if (!Info) {
        return;
    }
    KIRQL oldIrql;
    KeAcquireSpinLock(const_cast<PKSPIN_LOCK>(&Lock), &oldIrql);
    Info->version = DESKLENS_MIC_PROTOCOL_VERSION;
    Info->sample_rate = DESKLENS_MIC_SAMPLE_RATE;
    Info->channels = DESKLENS_MIC_CHANNELS;
    Info->bits_per_sample = DESKLENS_MIC_BITS_PER_SAMPLE;
    Info->buffer_bytes = DESKLENS_MIC_RING_CAPACITY;
    Info->buffered_bytes = BufferedBytes;
    Info->stream_active = StreamActive;
    Info->reserved = 0;
    Info->bytes_written = BytesWritten;
    Info->bytes_dropped_overflow = BytesDroppedOverflow;
    Info->underruns = Underruns;
    KeReleaseSpinLock(const_cast<PKSPIN_LOCK>(&Lock), oldIrql);
}

// ============================================================================
// Control Device Dispatch (\\.\DeskLensMic)
// ============================================================================

static NTSTATUS ControlCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    if (DeviceObject == g_ControlDevice) {
        Irp->IoStatus.Status = STATUS_SUCCESS;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_SUCCESS;
    }
    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    if (stack->MajorFunction == IRP_MJ_CREATE && g_PortClsCreate) {
        return g_PortClsCreate(DeviceObject, Irp);
    }
    if (stack->MajorFunction == IRP_MJ_CLOSE && g_PortClsClose) {
        return g_PortClsClose(DeviceObject, Irp);
    }
    Irp->IoStatus.Status = STATUS_INVALID_DEVICE_REQUEST;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_INVALID_DEVICE_REQUEST;
}

static NTSTATUS ControlDeviceIoControl(PDEVICE_OBJECT DeviceObject, PIRP Irp) {
    if (DeviceObject != g_ControlDevice) {
        return g_PortClsDeviceControl
            ? g_PortClsDeviceControl(DeviceObject, Irp)
            : STATUS_INVALID_DEVICE_REQUEST;
    }

    PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = stack->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = stack->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = stack->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    switch (code) {
    case IOCTL_DESKLENS_MIC_WRITE_PCM: {
        if (!Irp->AssociatedIrp.SystemBuffer || inLen == 0) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        ULONG written = g_RingBuffer.Write(
            static_cast<const BYTE*>(Irp->AssociatedIrp.SystemBuffer),
            inLen);
        info = written;
        break;
    }
    case IOCTL_DESKLENS_MIC_RESET: {
        g_RingBuffer.Reset();
        info = 0;
        break;
    }
    case IOCTL_DESKLENS_MIC_GET_INFO: {
        if (!Irp->AssociatedIrp.SystemBuffer || outLen < sizeof(DeskLensMicDriverInfo)) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        g_RingBuffer.Snapshot(static_cast<DeskLensMicDriverInfo*>(Irp->AssociatedIrp.SystemBuffer));
        info = sizeof(DeskLensMicDriverInfo);
        break;
    }
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS CreateControlDevice(PDRIVER_OBJECT DriverObject) {
    if (g_ControlDevice) {
        return STATUS_SUCCESS;
    }

    UNICODE_STRING devName;
    UNICODE_STRING dosName;
    UNICODE_STRING sddl;
    RtlInitUnicodeString(&devName, DESKLENS_MIC_NT_DEVICE_NAME_W);
    RtlInitUnicodeString(&dosName, DESKLENS_MIC_DOS_DEVICE_NAME_W);
    // Allow SYSTEM, Built-in Administrators, and interactive/local Authenticated Users to open \\.\DeskLensMic
    RtlInitUnicodeString(&sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;AU)");

    NTSTATUS status = IoCreateDeviceSecure(
        DriverObject,
        0,
        &devName,
        FILE_DEVICE_SOUND,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &sddl,
        &DESKLENS_MIC_CTRL_CLASS_GUID,
        &g_ControlDevice);
    if (!NT_SUCCESS(status)) {
        g_ControlDevice = nullptr;
        return status;
    }

    g_ControlDevice->Flags |= DO_BUFFERED_IO;
    status = IoCreateSymbolicLink(&dosName, &devName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(g_ControlDevice);
        g_ControlDevice = nullptr;
        return status;
    }

    g_ControlDevice->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static void DestroyControlDevice() {
    if (g_ControlDevice) {
        UNICODE_STRING dosName;
        RtlInitUnicodeString(&dosName, DESKLENS_MIC_DOS_DEVICE_NAME_W);
        IoDeleteSymbolicLink(&dosName);
        IoDeleteDevice(g_ControlDevice);
        g_ControlDevice = nullptr;
    }
}

static VOID DeskLensDriverUnload(_In_ PDRIVER_OBJECT DriverObject) {
    DestroyControlDevice();
    if (g_PortClsUnload) {
        g_PortClsUnload(DriverObject);
    }
}

// ============================================================================
// Topology Miniport Descriptors (Microphone Capture Jack -> Wave Bridge)
// ============================================================================

enum {
    TOPO_PIN_MIC_IN = 0,
    TOPO_PIN_BRIDGE_OUT = 1
};

enum {
    TOPO_NODE_MUTE = 0,
    TOPO_NODE_VOLUME = 1
};

static KSDATARANGE g_TopoPinDataRanges[] = {
    {
        sizeof(KSDATARANGE),
        0,
        0,
        0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
    }
};

static PKSDATARANGE g_TopoPinDataRangePtrs[] = {
    &g_TopoPinDataRanges[0]
};

static PCPIN_DESCRIPTOR g_TopoPins[] = {
    {
        0, 0, 0, nullptr,
        {
            0, nullptr, 0, nullptr,
            SIZEOF_ARRAY(g_TopoPinDataRangePtrs), g_TopoPinDataRangePtrs,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &KSNODETYPE_MICROPHONE,
            nullptr,
            0
        }
    },
    {
        0, 0, 0, nullptr,
        {
            0, nullptr, 0, nullptr,
            SIZEOF_ARRAY(g_TopoPinDataRangePtrs), g_TopoPinDataRangePtrs,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &KSCATEGORY_AUDIO,
            nullptr,
            0
        }
    }
};

static PCNODE_DESCRIPTOR g_TopoNodes[] = {
    {
        0, nullptr, &KSNODETYPE_MUTE, nullptr
    },
    {
        0, nullptr, &KSNODETYPE_VOLUME, nullptr
    }
};

static PCCONNECTION_DESCRIPTOR g_TopoConnections[] = {
    { PCFILTER_NODE, TOPO_PIN_MIC_IN,    TOPO_NODE_MUTE,   1 },
    { TOPO_NODE_MUTE, 0,                 TOPO_NODE_VOLUME, 1 },
    { TOPO_NODE_VOLUME, 0,               PCFILTER_NODE,    TOPO_PIN_BRIDGE_OUT }
};

static PCFILTER_DESCRIPTOR g_TopoFilterDescriptor = {
    0,
    nullptr,
    sizeof(PCPIN_DESCRIPTOR),
    SIZEOF_ARRAY(g_TopoPins),
    g_TopoPins,
    sizeof(PCNODE_DESCRIPTOR),
    SIZEOF_ARRAY(g_TopoNodes),
    g_TopoNodes,
    SIZEOF_ARRAY(g_TopoConnections),
    g_TopoConnections,
    0,
    nullptr
};

CMiniportTopologyDeskLens::CMiniportTopologyDeskLens(PUNKNOWN UnknownOuter)
    : CUnknown(UnknownOuter) {}

CMiniportTopologyDeskLens::~CMiniportTopologyDeskLens() {}

STDMETHODIMP CMiniportTopologyDeskLens::NonDelegatingQueryInterface(REFIID Interface, PVOID* Object) {
    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = static_cast<PUNKNOWN>(static_cast<PMINIPORTTOPOLOGY>(this));
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniport) ||
               IsEqualGUIDAligned(Interface, IID_IMiniportTopology)) {
        *Object = static_cast<PMINIPORTTOPOLOGY>(this);
    } else {
        *Object = nullptr;
        return E_NOINTERFACE;
    }
    reinterpret_cast<PUNKNOWN>(*Object)->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP CMiniportTopologyDeskLens::Init(
    _In_ PUNKNOWN UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTTOPOLOGY Port) {
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    UNREFERENCED_PARAMETER(Port);
    return STATUS_SUCCESS;
}

STDMETHODIMP CMiniportTopologyDeskLens::GetDescription(_Out_ PPCFILTER_DESCRIPTOR* OutFilterDescriptor) {
    if (!OutFilterDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutFilterDescriptor = &g_TopoFilterDescriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP CMiniportTopologyDeskLens::DataRangeIntersection(
    _In_ ULONG PinId,
    _In_ PKSDATARANGE DataRange,
    _In_ PKSDATARANGE MatchingDataRange,
    _In_ ULONG OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG ResultantFormatLength) {
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(ResultantFormat);
    UNREFERENCED_PARAMETER(ResultantFormatLength);
    return STATUS_NOT_IMPLEMENTED;
}

// ============================================================================
// WaveRT Miniport Descriptors (48 kHz Mono 16-bit PCM Capture)
// ============================================================================

enum {
    WAVE_PIN_CAPTURE_HOST = 0,
    WAVE_PIN_CAPTURE_BRIDGE = 1
};

static KSDATARANGE_AUDIO g_WaveCaptureFormats[] = {
    {
        {
            sizeof(KSDATARANGE_AUDIO),
            0,
            0,
            0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        DESKLENS_MIC_CHANNELS,
        DESKLENS_MIC_BITS_PER_SAMPLE,
        DESKLENS_MIC_BITS_PER_SAMPLE,
        DESKLENS_MIC_SAMPLE_RATE,
        DESKLENS_MIC_SAMPLE_RATE
    }
};

static PKSDATARANGE g_WaveCaptureRangePtrs[] = {
    reinterpret_cast<PKSDATARANGE>(&g_WaveCaptureFormats[0])
};

static KSDATARANGE g_WaveBridgeFormats[] = {
    {
        sizeof(KSDATARANGE),
        0,
        0,
        0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
    }
};

static PKSDATARANGE g_WaveBridgeRangePtrs[] = {
    &g_WaveBridgeFormats[0]
};

static PCPIN_DESCRIPTOR g_WavePins[] = {
    {
        DESKLENS_MIC_WAVE_CAPTURE_PIN_COUNT,
        DESKLENS_MIC_WAVE_CAPTURE_PIN_COUNT,
        0,
        nullptr,
        {
            0, nullptr, 0, nullptr,
            SIZEOF_ARRAY(g_WaveCaptureRangePtrs), g_WaveCaptureRangePtrs,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_SINK,
            &KSCATEGORY_DESKLENS_MIC_PIN,
            nullptr,
            0
        }
    },
    {
        0, 0, 0, nullptr,
        {
            0, nullptr, 0, nullptr,
            SIZEOF_ARRAY(g_WaveBridgeRangePtrs), g_WaveBridgeRangePtrs,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &KSCATEGORY_AUDIO,
            nullptr,
            0
        }
    }
};

static PCCONNECTION_DESCRIPTOR g_WaveConnections[] = {
    { PCFILTER_NODE, WAVE_PIN_CAPTURE_BRIDGE, PCFILTER_NODE, WAVE_PIN_CAPTURE_HOST }
};

static PCFILTER_DESCRIPTOR g_WaveFilterDescriptor = {
    0,
    nullptr,
    sizeof(PCPIN_DESCRIPTOR),
    SIZEOF_ARRAY(g_WavePins),
    g_WavePins,
    0,
    0,
    nullptr,
    SIZEOF_ARRAY(g_WaveConnections),
    g_WaveConnections,
    0,
    nullptr
};

CMiniportWaveRTDeskLens::CMiniportWaveRTDeskLens(PUNKNOWN UnknownOuter)
    : CUnknown(UnknownOuter) {}

CMiniportWaveRTDeskLens::~CMiniportWaveRTDeskLens() {}

STDMETHODIMP CMiniportWaveRTDeskLens::NonDelegatingQueryInterface(REFIID Interface, PVOID* Object) {
    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = static_cast<PUNKNOWN>(static_cast<PMINIPORTWAVERT>(this));
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniport) ||
               IsEqualGUIDAligned(Interface, IID_IMiniportWaveRT)) {
        *Object = static_cast<PMINIPORTWAVERT>(this);
    } else {
        *Object = nullptr;
        return E_NOINTERFACE;
    }
    reinterpret_cast<PUNKNOWN>(*Object)->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP CMiniportWaveRTDeskLens::Init(
    _In_ PUNKNOWN UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTWAVERT Port) {
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    UNREFERENCED_PARAMETER(Port);
    return STATUS_SUCCESS;
}

STDMETHODIMP CMiniportWaveRTDeskLens::GetDescription(_Out_ PPCFILTER_DESCRIPTOR* OutFilterDescriptor) {
    if (!OutFilterDescriptor) {
        return STATUS_INVALID_PARAMETER;
    }
    *OutFilterDescriptor = &g_WaveFilterDescriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP CMiniportWaveRTDeskLens::DataRangeIntersection(
    _In_ ULONG PinId,
    _In_ PKSDATARANGE DataRange,
    _In_ PKSDATARANGE MatchingDataRange,
    _In_ ULONG OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG ResultantFormatLength) {
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(ResultantFormat);
    UNREFERENCED_PARAMETER(ResultantFormatLength);
    return STATUS_NOT_IMPLEMENTED;
}

STDMETHODIMP CMiniportWaveRTDeskLens::GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION OutDeviceDescription) {
    if (!OutDeviceDescription) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(OutDeviceDescription, sizeof(DEVICE_DESCRIPTION));
    OutDeviceDescription->Version = DEVICE_DESCRIPTION_VERSION;
    OutDeviceDescription->Master = TRUE;
    OutDeviceDescription->ScatterGather = TRUE;
    OutDeviceDescription->Dma32BitAddresses = TRUE;
    OutDeviceDescription->Dma64BitAddresses = TRUE;
    OutDeviceDescription->InterfaceType = Internal;
    OutDeviceDescription->MaximumLength = 0x10000;
    return STATUS_SUCCESS;
}

STDMETHODIMP CMiniportWaveRTDeskLens::NewStream(
    _Out_ PMINIPORTWAVERTSTREAM* OutStream,
    _In_ PPORTWAVERTSTREAM OuterUnknown,
    _In_ ULONG Pin,
    _In_ BOOLEAN Capture,
    _In_ PKSDATAFORMAT DataFormat) {
    if (!OutStream || !Capture || Pin != WAVE_PIN_CAPTURE_HOST) {
        return STATUS_INVALID_PARAMETER;
    }

    auto* stream = new (NonPagedPoolNx, DESKLENS_MIC_POOL_TAG) CMiniportWaveRTStreamDeskLens(nullptr);
    if (!stream) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NTSTATUS status = stream->Init(this, OuterUnknown, Pin, Capture, DataFormat);
    if (!NT_SUCCESS(status)) {
        stream->Release();
        return status;
    }

    *OutStream = static_cast<PMINIPORTWAVERTSTREAM>(stream);
    (*OutStream)->AddRef();
    return STATUS_SUCCESS;
}

// ============================================================================
// WaveRT Capture Stream (10 ms Timer/DPC Pumping Ring Buffer -> WaveRT Cyclic DMA)
// ============================================================================

CMiniportWaveRTStreamDeskLens::CMiniportWaveRTStreamDeskLens(PUNKNOWN UnknownOuter)
    : CUnknown(UnknownOuter),
      m_Miniport(nullptr),
      m_PortStream(nullptr),
      m_NotificationEvent(nullptr),
      m_BufferMdl(nullptr),
      m_BufferVa(nullptr),
      m_BufferSize(0),
      m_NotificationCount(0),
      m_WriteOffset(0),
      m_TotalFramesTransferred(0),
      m_State(KSSTATE_STOP),
      m_TimerRunning(FALSE) {
    KeInitializeTimer(&m_Timer);
    KeInitializeDpc(&m_TimerDpc, TimerDpcRoutine, this);
}

CMiniportWaveRTStreamDeskLens::~CMiniportWaveRTStreamDeskLens() {
    StopTimer();
    if (m_PortStream) {
        m_PortStream->Release();
        m_PortStream = nullptr;
    }
    if (m_Miniport) {
        m_Miniport->Release();
        m_Miniport = nullptr;
    }
}

STDMETHODIMP CMiniportWaveRTStreamDeskLens::NonDelegatingQueryInterface(REFIID Interface, PVOID* Object) {
    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = static_cast<PUNKNOWN>(static_cast<PMINIPORTWAVERTSTREAM>(this));
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStream)) {
        *Object = static_cast<PMINIPORTWAVERTSTREAM>(this);
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStreamNotification)) {
        *Object = static_cast<PMINIPORTWAVERTSTREAMNOTIFICATION>(this);
    } else {
        *Object = nullptr;
        return E_NOINTERFACE;
    }
    reinterpret_cast<PUNKNOWN>(*Object)->AddRef();
    return STATUS_SUCCESS;
}

NTSTATUS CMiniportWaveRTStreamDeskLens::Init(
    _In_ CMiniportWaveRTDeskLens* Miniport,
    _In_ PPORTWAVERTSTREAM PortStream,
    _In_ ULONG Pin,
    _In_ BOOLEAN Capture,
    _In_ PKSDATAFORMAT DataFormat) {
    UNREFERENCED_PARAMETER(Pin);
    UNREFERENCED_PARAMETER(Capture);

    if (!DataFormat || !PortStream) {
        return STATUS_INVALID_PARAMETER;
    }

    if (DataFormat->FormatSize >= sizeof(KSDATAFORMAT_WAVEFORMATEX)) {
        auto* wf = reinterpret_cast<PKSDATAFORMAT_WAVEFORMATEX>(DataFormat);
        if (wf->WaveFormatEx.nSamplesPerSec != DESKLENS_MIC_SAMPLE_RATE ||
            wf->WaveFormatEx.nChannels != DESKLENS_MIC_CHANNELS ||
            wf->WaveFormatEx.wBitsPerSample != DESKLENS_MIC_BITS_PER_SAMPLE) {
            return STATUS_NOT_SUPPORTED;
        }
    }

    m_Miniport = Miniport;
    if (m_Miniport) {
        m_Miniport->AddRef();
    }
    m_PortStream = PortStream;
    m_PortStream->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::AllocateAudioBuffer(
    _In_ ULONG RequestedSize,
    _Out_ PMDL* AudioBufferMdl,
    _Out_ ULONG* ActualSize,
    _Out_ ULONG* OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE* CacheType) {
    return AllocateBufferWithNotification(0, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID) CMiniportWaveRTStreamDeskLens::FreeAudioBuffer(
    _In_opt_ PMDL AudioBufferMdl,
    _In_ ULONG BufferSize) {
    FreeBufferWithNotification(AudioBufferMdl, BufferSize);
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::AllocateBufferWithNotification(
    _In_ ULONG NotificationCount,
    _In_ ULONG RequestedSize,
    _Out_ PMDL* AudioBufferMdl,
    _Out_ ULONG* ActualSize,
    _Out_ ULONG* OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE* CacheType) {
    if (!AudioBufferMdl || !ActualSize || !OffsetFromFirstPage || !CacheType || RequestedSize == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    ULONG size = (RequestedSize + 15u) & ~15u;
    PMDL mdl = m_PortStream->AllocatePagesForMdl(PHYSICAL_ADDRESS{ 0 }, size);
    if (!mdl) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PVOID va = m_PortStream->MapAllocatedPages(mdl, MmCached);
    if (!va) {
        m_PortStream->FreePagesFromMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(va, size);
    m_BufferMdl = mdl;
    m_BufferVa = static_cast<PBYTE>(va);
    m_BufferSize = size;
    m_NotificationCount = NotificationCount;
    m_WriteOffset = 0;
    m_TotalFramesTransferred = 0;

    *AudioBufferMdl = mdl;
    *ActualSize = size;
    *OffsetFromFirstPage = 0;
    *CacheType = MmCached;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID) CMiniportWaveRTStreamDeskLens::FreeBufferWithNotification(
    _In_ PMDL AudioBufferMdl,
    _In_ ULONG BufferSize) {
    UNREFERENCED_PARAMETER(BufferSize);
    StopTimer();
    if (m_BufferVa && AudioBufferMdl) {
        m_PortStream->UnmapAllocatedPages(m_BufferVa, AudioBufferMdl);
        m_BufferVa = nullptr;
    }
    if (AudioBufferMdl) {
        m_PortStream->FreePagesFromMdl(AudioBufferMdl);
        if (AudioBufferMdl == m_BufferMdl) {
            m_BufferMdl = nullptr;
        }
    }
    m_BufferSize = 0;
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::RegisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
    m_NotificationEvent = NotificationEvent;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::UnregisterNotificationEvent(_In_ PKEVENT NotificationEvent) {
    if (m_NotificationEvent == NotificationEvent) {
        m_NotificationEvent = nullptr;
    }
    return STATUS_SUCCESS;
}

void CMiniportWaveRTStreamDeskLens::StopTimer() {
    if (m_TimerRunning) {
        KeCancelTimer(&m_Timer);
        KeFlushQueuedDpcs();
        m_TimerRunning = FALSE;
    }
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_RingBuffer.StreamActive), 0);
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::SetState(_In_ KSSTATE State) {
    m_State = State;
    if (State == KSSTATE_RUN) {
        if (!m_TimerRunning) {
            LARGE_INTEGER dueTime;
            dueTime.QuadPart = -10 * 1000 * 10; // 10 ms initial due time
            m_TimerRunning = TRUE;
            InterlockedExchange(reinterpret_cast<volatile LONG*>(&g_RingBuffer.StreamActive), 1);
            KeSetTimerEx(&m_Timer, dueTime, 10, &m_TimerDpc);
        }
    } else {
        StopTimer();
        if (State == KSSTATE_STOP) {
            m_WriteOffset = 0;
            m_TotalFramesTransferred = 0;
        }
    }
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::GetPosition(_Out_ PKSAUDIO_POSITION Position) {
    if (!Position) {
        return STATUS_INVALID_PARAMETER;
    }
    Position->PlayOffset = m_TotalFramesTransferred;
    Position->WriteOffset = m_WriteOffset;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY* HwLatency) {
    if (!HwLatency) {
        return STATUS_INVALID_PARAMETER;
    }
    HwLatency->FifoSize = DESKLENS_MIC_BYTES_PER_SEC / 100u; // 10 ms
    HwLatency->ChipsetDelay = 0;
    HwLatency->CodecDelay = 0;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER* Register) {
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CMiniportWaveRTStreamDeskLens::GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER* Register) {
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

VOID CMiniportWaveRTStreamDeskLens::TimerDpcRoutine(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2) {
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);
    auto* self = static_cast<CMiniportWaveRTStreamDeskLens*>(DeferredContext);
    if (self) {
        self->OnTimerTick();
    }
}

void CMiniportWaveRTStreamDeskLens::OnTimerTick() {
    if (m_State != KSSTATE_RUN || !m_BufferVa || m_BufferSize == 0) {
        return;
    }

    // 10 ms at 48 kHz mono 16-bit PCM = 480 frames = 960 bytes
    const ULONG chunkBytes = DESKLENS_MIC_BYTES_PER_SEC / 100u;
    ULONG prevPeriod = 0;
    ULONG newPeriod = 0;
    ULONG periodBytes = (m_NotificationCount > 0) ? (m_BufferSize / m_NotificationCount) : m_BufferSize;

    if (periodBytes > 0) {
        prevPeriod = m_WriteOffset / periodBytes;
    }

    ULONG firstPart = m_BufferSize - m_WriteOffset;
    if (firstPart > chunkBytes) {
        firstPart = chunkBytes;
    }
    g_RingBuffer.Read(m_BufferVa + m_WriteOffset, firstPart);
    if (chunkBytes > firstPart) {
        g_RingBuffer.Read(m_BufferVa, chunkBytes - firstPart);
    }

    m_WriteOffset = (m_WriteOffset + chunkBytes) % m_BufferSize;
    m_TotalFramesTransferred += chunkBytes;

    if (periodBytes > 0) {
        newPeriod = m_WriteOffset / periodBytes;
        if (newPeriod != prevPeriod && m_NotificationEvent) {
            KeSetEvent(m_NotificationEvent, 0, FALSE);
        }
    }
}

// ============================================================================
// PortCls Adapter Registration & DriverEntry
// ============================================================================

static NTSTATUS InstallSubdevice(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PWSTR Name,
    _In_ REFGUID PortClassId,
    _In_ REFGUID MiniportClassId,
    _Out_opt_ PUNKNOWN* OutMiniport,
    _Out_opt_ PUNKNOWN* OutPort) {
    UNREFERENCED_PARAMETER(Irp);
    PPORT port = nullptr;
    PUNKNOWN miniport = nullptr;

    NTSTATUS status = PcNewPort(&port, PortClassId);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (IsEqualGUIDAligned(MiniportClassId, CLSID_PortWaveRT)) {
        auto* waveMiniport = new (NonPagedPoolNx, DESKLENS_MIC_POOL_TAG) CMiniportWaveRTDeskLens(nullptr);
        miniport = static_cast<PUNKNOWN>(static_cast<PMINIPORTWAVERT>(waveMiniport));
    } else {
        auto* topoMiniport = new (NonPagedPoolNx, DESKLENS_MIC_POOL_TAG) CMiniportTopologyDeskLens(nullptr);
        miniport = static_cast<PUNKNOWN>(static_cast<PMINIPORTTOPOLOGY>(topoMiniport));
    }

    if (!miniport) {
        port->Release();
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    miniport->AddRef();

    PRESOURCELIST resources = nullptr;
    PcNewResourceList(&resources, nullptr, NonPagedPoolNx, nullptr, 0);

    status = port->Init(DeviceObject, Irp, miniport, nullptr, resources);
    if (resources) {
        resources->Release();
    }

    if (NT_SUCCESS(status)) {
        status = PcRegisterSubdevice(DeviceObject, Name, port);
    }

    if (NT_SUCCESS(status)) {
        if (OutMiniport) {
            *OutMiniport = miniport;
            miniport->AddRef();
        }
        if (OutPort) {
            *OutPort = port;
            port->AddRef();
        }
    }

    miniport->Release();
    port->Release();
    return status;
}

static NTSTATUS StartDevice(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PRESOURCELIST ResourceList) {
    UNREFERENCED_PARAMETER(ResourceList);

    PUNKNOWN wavePort = nullptr;
    PUNKNOWN topoPort = nullptr;

    NTSTATUS status = InstallSubdevice(
        DeviceObject, Irp, L"Wave", CLSID_PortWaveRT, CLSID_PortWaveRT, nullptr, &wavePort);
    if (NT_SUCCESS(status)) {
        status = InstallSubdevice(
            DeviceObject, Irp, L"Topology", CLSID_PortTopology, CLSID_PortTopology, nullptr, &topoPort);
    }

    if (NT_SUCCESS(status) && wavePort && topoPort) {
        status = PcRegisterPhysicalConnection(
            DeviceObject,
            topoPort, TOPO_PIN_BRIDGE_OUT,
            wavePort, WAVE_PIN_CAPTURE_BRIDGE);
    }

    if (wavePort) {
        wavePort->Release();
    }
    if (topoPort) {
        topoPort->Release();
    }
    return status;
}

static NTSTATUS AddDevice(_In_ PDRIVER_OBJECT DriverObject, _In_ PDEVICE_OBJECT PhysicalDeviceObject) {
    NTSTATUS status = CreateControlDevice(DriverObject);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    return PcAddAdapterDevice(DriverObject, PhysicalDeviceObject, StartDevice, 2, 0);
}

extern "C" NTSTATUS DriverEntry(_In_ PDRIVER_OBJECT DriverObject, _In_ PUNICODE_STRING RegistryPath) {
    g_RingBuffer.Initialize();

    NTSTATUS status = PcInitializeAdapterDriver(
        DriverObject,
        RegistryPath,
        AddDevice);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    g_PortClsCreate = DriverObject->MajorFunction[IRP_MJ_CREATE];
    g_PortClsClose = DriverObject->MajorFunction[IRP_MJ_CLOSE];
    g_PortClsDeviceControl = DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL];
    g_PortClsUnload = DriverObject->DriverUnload;

    DriverObject->MajorFunction[IRP_MJ_CREATE] = ControlCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = ControlCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = ControlDeviceIoControl;
    DriverObject->DriverUnload = DeskLensDriverUnload;

    return STATUS_SUCCESS;
}
