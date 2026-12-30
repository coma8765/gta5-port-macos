#pragma once
#include <array>
#include <string_view>

namespace ps5::services {
// Already implemented by scoped providers. Restrict live reuse to audited
// entry points. NIDs from ps5rs 6122a08e data/stubs/by_library.
inline constexpr std::array<std::string_view, 3> agc_state_nids{
    "6nths4DHNrs", // sceAgcCbMemsetExclusive
    "AAeX-U5-P3M", // sceAgcGetDefaultCxStateFlat
    "vieBRwlh1Lw"  // sceAgcUpdateInterpolantMapping
};
struct LocalOffer { std::string_view module, nid; };
inline constexpr LocalOffer live_reuse[]{
    {"libSceAgc.prx", agc_state_nids[0]}, // sceAgcCbMemsetExclusive
    {"libSceAgc.prx", "fd5Bp5tGTgo"}, // sceAgcFuseShaderHalves
    {"libSceAgc.prx", agc_state_nids[1]}, // sceAgcGetDefaultCxStateFlat
    {"libSceAgc.prx", agc_state_nids[2]}, // sceAgcUpdateInterpolantMapping
    {"libSceAgc.prx", "KT-hTp-Ch14"}, // sceAgcAcbAcquireMem
    {"libSceAgc.prx", "gQkqkLttcpw"}, // sceAgcAcbAtomicGds
    {"libSceAgc.prx", "XKKuA6VkSRc"}, // sceAgcAcbAtomicMem
    {"libSceAgc.prx", "qyM2bxYFPAk"}, // sceAgcAcbCondExec
    {"libSceAgc.prx", "qzMN2XKGA4k"}, // sceAgcAcbCopyData
    {"libSceAgc.prx", "j3EtxFkSIhQ"}, // sceAgcAcbDispatchIndirect
    {"libSceAgc.prx", "-RnpfpxIhec"}, // sceAgcAcbDmaData
    {"libSceAgc.prx", "cFazmnXpJOE"}, // sceAgcAcbEventWrite
    {"libSceAgc.prx", "e1DFTg+Sd8U"}, // sceAgcAcbJump
    {"libSceAgc.prx", "q4VuU-QsLOE"}, // sceAgcAcbMemSemaphore
    {"libSceAgc.prx", "6mFxkVqdmbQ"}, // sceAgcAcbPopMarker
    {"libSceAgc.prx", "szG7hz2yEhA"}, // sceAgcAcbPrimeUtcl2
    {"libSceAgc.prx", "cpCILPya5Zk"}, // sceAgcAcbPushMarker
    {"libSceAgc.prx", "JrtiDtKeS38"}, // sceAgcAcbResetQueue
    {"libSceAgc.prx", "DwICrVxerkY"}, // sceAgcAcbRewind
    {"libSceAgc.prx", "ebixW91gpPw"}, // sceAgcAcbSetFlip
    {"libSceAgc.prx", "xAeBOa0A3kk"}, // sceAgcAcbSetMarker
    {"libSceAgc.prx", "htn36gPnBk4"}, // sceAgcAcbWaitRegMem
    {"libSceAgc.prx", "eZ4+17OQz4Q"}, // sceAgcAcbWriteData
    {"libSceAgc.prx", "3ZWa3AoyWZQ"}, // sceAgcAsyncCondExecPatchSetCommandAddress
    {"libSceAgc.prx", "k-JpyR2dYAM"}, // sceAgcAsyncCondExecPatchSetEnd
    {"libSceAgc.prx", "eWaWyFegzgQ"}, // sceAgcAsyncRewindPatchSetRewindState
    {"libSceAgc.prx", "GXBlM-ekzrI"}, // sceAgcBranchPatchSetCompareAddress
    {"libSceAgc.prx", "w1KFAHVqpaU"}, // sceAgcCbBranch
    {"libSceAgc.prx", "7toV+elXqNM"}, // sceAgcCbCondWrite
    {"libSceAgc.prx", "MDLD5Ly94Xk"}, // sceAgcCbSetUcRegisterRangeDirect
    {"libSceAgc.prx", "03RZmELWWzw"}, // sceAgcCbSetUcRegistersDirect
    {"libSceAgc.prx", "YWTKOju587o"}, // sceAgcCondExecPatchSetCommandAddress
    {"libSceAgc.prx", "ORWsxIbk4TE"}, // sceAgcCondExecPatchSetEnd
    {"libSceAgc.prx", "zARR5aCmkoY"}, // sceAgcDcbAtomicGds
    {"libSceAgc.prx", "1-gUn1PI4Sw"}, // sceAgcDcbAtomicMem
    {"libSceAgc.prx", "BIPexNBSGog"}, // sceAgcDcbCondExec
    {"libSceAgc.prx", "qj7QZpgr9Uw"}, // sceAgcDcbContextStateOp
    {"libSceAgc.prx", "1rZSWUv1IRc"}, // sceAgcDcbCopyData
    {"libSceAgc.prx", "CtB+A9-VxO0"}, // sceAgcDcbDispatchIndirect
    {"libSceAgc.prx", "WmAc2MEj6Io"}, // sceAgcDcbDmaData
    {"libSceAgc.prx", "q88lQ+GP5Yk"}, // sceAgcDcbDrawIndex
    {"libSceAgc.prx", "t1vNu082-jM"}, // sceAgcDcbDrawIndexIndirect
    {"libSceAgc.prx", "ypVBz4uPKcQ"}, // sceAgcDcbDrawIndexIndirectMulti
    {"libSceAgc.prx", "Rlx+bykm0r0"}, // sceAgcDcbDrawIndexMultiInstanced
    {"libSceAgc.prx", "B+aG9DUnTKA"}, // sceAgcDcbDrawIndexOffset
    {"libSceAgc.prx", "1q1titRBL6o"}, // sceAgcDcbDrawIndirect
    {"libSceAgc.prx", "kUlvghKs-mA"}, // sceAgcDcbDrawIndirectMulti
    {"libSceAgc.prx", "vuSXe69VILM"}, // sceAgcDcbGetLodStats
    {"libSceAgc.prx", "xSAR0LTcRKM"}, // sceAgcDcbJump
    {"libSceAgc.prx", "G0jrLdvEqDw"}, // sceAgcDcbMemSemaphore
    {"libSceAgc.prx", "H7uZqCoNuWk"}, // sceAgcDcbPopMarker
    {"libSceAgc.prx", "jt3pl7EN17o"}, // sceAgcDcbPrimeUtcl2
    {"libSceAgc.prx", "+kSrjIVxKFE"}, // sceAgcDcbPushMarker
    {"libSceAgc.prx", "zfcxg-ewMK8"}, // sceAgcDcbRewind
    {"libSceAgc.prx", "RmaJwLtc8rY"}, // sceAgcDcbSetBaseIndirectArgs
    {"libSceAgc.prx", "LHFXRrlTPD8"}, // sceAgcDcbSetCxRegisterDirect
    {"libSceAgc.prx", "l4fM9K-Lyks"}, // sceAgcDcbSetIndexBuffer
    {"libSceAgc.prx", "8N2tmT3jmC8"}, // sceAgcDcbSetIndexCount
    {"libSceAgc.prx", "0o3VDdtA6nM"}, // sceAgcDcbSetIndexIndirectArgs
    {"libSceAgc.prx", "QhCbS4X9Rl8"}, // sceAgcDcbSetMarker
    {"libSceAgc.prx", "tSBxhAPyytQ"}, // sceAgcDcbSetNumInstances
    {"libSceAgc.prx", "bbFueFP+J4k"}, // sceAgcDcbSetPredication
    {"libSceAgc.prx", "pFLArOT53+w"}, // sceAgcDcbSetShRegisterDirect
    {"libSceAgc.prx", "w4-d0n60hdo"}, // sceAgcDcbSetUcRegisterDirect
    {"libSceAgc.prx", "u2T2DiA5hRI"}, // sceAgcDcbStallCommandBufferParser
    {"libSceAgc.prx", "IxYiarKlXxM"}, // sceAgcDmaDataPatchSetDstAddressOrOffset
    {"libSceAgc.prx", "cdDRpqcFGbU"}, // sceAgcDmaDataPatchSetSrcAddressOrOffsetOrImmediate
    {"libSceAgc.prx", "dolOmWH+huQ"}, // sceAgcGetFusedShaderSize
    {"libSceAgc.prx", "Lkf86B98qPc"}, // sceAgcGetPacketSize
    {"libSceAgc.prx", "MlEw1feXcjg"}, // sceAgcQueueEndOfPipeActionPatchData
    {"libSceAgc.prx", "J8YCgfKAMQs"}, // sceAgcQueueEndOfPipeActionPatchGcrCntl
    {"libSceAgc.prx", "T9fjQIINoeE"}, // sceAgcQueueEndOfPipeActionPatchType
    {"libSceAgc.prx", "ziVA3whp3p4"}, // sceAgcRewindPatchSetRewindState
    {"libSceAgc.prx", "whb1RL7K4Ss"}, // sceAgcSetCxRegIndirectPatchSetNumRegisters
    {"libSceAgc.prx", "K2mciNVxUCE"}, // sceAgcSetNop
    {"libSceAgc.prx", "w6Dj1VJt5qY"}, // sceAgcSetPacketPredication
    {"libSceAgc.prx", "n8vgpaQg6dA"}, // sceAgcSetRangePredication
    {"libSceAgc.prx", "nCUgItdN2ms"}, // sceAgcSetShRegIndirectPatchSetNumRegisters
    {"libSceAgc.prx", "fRG-JOH5+sI"}, // sceAgcSetUcRegIndirectPatchSetNumRegisters
    {"libSceAgc.prx", "Y3ymLfZ1384"}, // sceAgcUpdatePrimState
    {"libSceAgcDriver.prx", "Zw7uUVPulbw"}, // sceAgcDriverGetEqContextId
    {"libSceAgcDriver.prx", "5CdQTZIQPxM"}, // sceAgcDriverGetEqEventType
    {"libSceAgcDriver.prx", "Ddwk4gLT5j0"}, // sceAgcDriverIsCaptureInProgress
    {"libSceAgcDriver.prx", "+TN0oRTBxJQ"}, // sceAgcDriverIsTraceInProgress
    {"libSceAgcDriver.prx", "SAfhzJPcjuk"}, // sceAgcDriverRequestCaptureStart
    {"libSceAgcDriver.prx", "FOwvmNlFLjM"}, // sceAgcDriverRequestCaptureStop
    {"libSceAgcDriver.prx", "Xq5WmbwPTnQ"}, // sceAgcDriverTriggerCapture
    {"libSceAudioOut.prx", "s1--uE9mBFw"}, // sceAudioOutClose
    {"libSceAudioOut.prx", "JfEPXVxhFqA"}, // sceAudioOutInit
    {"libSceAudioOut.prx", "ekNvsT22rsY"}, // sceAudioOutOpen
    {"libSceAudioOut.prx", "QOQtbeDqsT4"}, // sceAudioOutOutput
    {"libSceRtc.prx", "ZPD1YOKI+Kw"}, // sceRtcGetCurrentClockLocalTime
    {"libSceSystemService.prx", "656LMQSrg6U"}, // sceSystemServiceReceiveEvent
    {"libc.prx", "uodLYyUip20"}, // fclose
    {"libc.prx", "LxcEU+ICu8U"}, // feof
    {"libc.prx", "xeYO4u7uyJ0"}, // fopen
    {"libc.prx", "lbB+UlZqVG0"}, // fread
    {"libc.prx", "rQFVBXp-Cxg"}, // fseek
    {"libc.prx", "Qazy8LmXTvw"}, // ftell
    {"libc.prx", "+P6FRGH4LfA"}, // memmove
    {"libc.prx", "mXlxhmLNMPg"}, // strtol
    {"libc.prx", "WkkeywLJcgU"}, // wcslen
    {"libSceAgcDriver.prx", "w2rJhmD+dsE"}, // sceAgcDriverAddEqEvent
    {"libSceAgcDriver.prx", "DL2RXaXOy88"}, // sceAgcDriverDeleteEqEvent
    {"libkernel.prx", "D0OdFMjp46I"}, // sceKernelCreateEqueue
    {"libkernel.prx", "jpFjmgAC5AE"}, // sceKernelDeleteEqueue
    {"libkernel.prx", "fzyMKs9kim0"}, // sceKernelWaitEqueue
    {"libkernel.prx", "UK2Tl2DWUns"}, // sceKernelClose
    {"libkernel.prx", "1G3lF1Gg1k8"}, // sceKernelOpen
    {"libkernel.prx", "Cg4srZ6TKbU"}, // sceKernelRead
    {"libkernel.prx", "1jfXLRVzisc"}, // sceKernelUsleep
};
}
