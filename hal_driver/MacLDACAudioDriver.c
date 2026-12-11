#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreAudio/AudioHardware.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

// Unique Factory UUID: A8E3D912-4F7C-4A21-9B10-5E8C31D7F204
#define kPlugIn_FactoryUUID CFUUIDGetConstantUUIDWithBytes(NULL, \
    0xA8, 0xE3, 0xD9, 0x12, 0x4F, 0x7C, 0x4A, 0x21, \
    0x9B, 0x10, 0x5E, 0x8C, 0x31, 0xD7, 0xF2, 0x04)

#define kDevice_Name         "WH-1000XM4 (LDAC)"
#define kDevice_Manufacturer "MacLDACPlayer"
#define kDevice_UID          "com.macldac.audio.virtual.device"
#define kDevice_ModelUID     "com.macldac.audio.virtual.model"

enum {
    kObjectID_PlugIn        = kAudioObjectPlugInObject, // 1
    kObjectID_Device        = 2,
    kObjectID_Stream_Input  = 3,
    kObjectID_Stream_Output = 4,
    kObjectID_Volume_Output = 5,
    kObjectID_Mute_Output   = 6
};

#define kNumberOfChannels      2u
#define kRingBufferFrames      65536u
#define kZeroTimeStampPeriod   16384u // >= 10923 required by AudioServerPlugIn.h
#define kSafetyOffsetFrames    128u
#define kVolumeMinDB           (-96.0f)
#define kVolumeMaxDB           (0.0f)

static const Float64 kSupportedSampleRates[] = { 44100.0, 48000.0, 88200.0, 96000.0 };
#define kNumSupportedSampleRates (sizeof(kSupportedSampleRates) / sizeof(kSupportedSampleRates[0]))

// Global Driver State
static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t          gStateMutex = PTHREAD_MUTEX_INITIALIZER;
static os_unfair_lock           gIOMutex = OS_UNFAIR_LOCK_INIT;
static UInt32                   gRefCount = 0;

static Float64                  gSampleRate = 96000.0;
static UInt32                   gIOClientCount = 0;
static UInt64                   gClockAnchorHostTime = 0;
static UInt64                   gClockSeed = 1;
static Float64                  gHostTicksPerFrame = 0.0;
static mach_timebase_info_data_t gTimebase = {0, 0};

// Volume & Mute state (Output Master)
static Float32                  gVolumeScalar = 1.0f;
static Boolean                  gMuted = false;

// Sample-time indexed stereo Float32 loopback ring buffer
static Float32                  gRingBuffer[kRingBufferFrames * kNumberOfChannels];
static UInt64                   gLastWriteEndSample = 0;
static Boolean                  gHasWrittenAudio = false;

static void update_host_ticks_per_frame(void) {
    if (gTimebase.denom == 0) {
        mach_timebase_info(&gTimebase);
    }
    Float64 nsPerTick = (Float64)gTimebase.numer / (Float64)gTimebase.denom;
    Float64 ticksPerSec = 1000000000.0 / nsPerTick;
    gHostTicksPerFrame = ticksPerSec / gSampleRate;
}

static Float32 scalar_to_db(Float32 scalar) {
    if (scalar <= 0.0f) return kVolumeMinDB;
    if (scalar >= 1.0f) return kVolumeMaxDB;
    return kVolumeMinDB + (scalar * (kVolumeMaxDB - kVolumeMinDB));
}

static Float32 db_to_scalar(Float32 db) {
    if (db <= kVolumeMinDB) return 0.0f;
    if (db >= kVolumeMaxDB) return 1.0f;
    return (db - kVolumeMinDB) / (kVolumeMaxDB - kVolumeMinDB);
}

static Float32 scalar_to_linear_gain(Float32 scalar) {
    if (scalar <= 0.001f) return 0.0f;
    if (scalar >= 0.999f) return 1.0f;
    return powf(scalar, 2.2f);
}

static void fill_asbd(AudioStreamBasicDescription *asbd, Float64 sr) {
    memset(asbd, 0, sizeof(*asbd));
    asbd->mSampleRate       = sr;
    asbd->mFormatID         = kAudioFormatLinearPCM;
    asbd->mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagsNativeEndian;
    asbd->mBytesPerPacket   = sizeof(Float32) * kNumberOfChannels;
    asbd->mFramesPerPacket  = 1;
    asbd->mBytesPerFrame    = sizeof(Float32) * kNumberOfChannels;
    asbd->mChannelsPerFrame = kNumberOfChannels;
    asbd->mBitsPerChannel   = 32;
}

// Forward declarations
static HRESULT STDMETHODCALLTYPE Driver_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG   STDMETHODCALLTYPE Driver_AddRef(void *inDriver);
static ULONG   STDMETHODCALLTYPE Driver_Release(void *inDriver);
static OSStatus STDMETHODCALLTYPE Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus STDMETHODCALLTYPE Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDesc, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceID);
static OSStatus STDMETHODCALLTYPE Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID);
static OSStatus STDMETHODCALLTYPE Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus STDMETHODCALLTYPE Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus STDMETHODCALLTYPE Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt64 inChangeAction, void *inChangeInfo);
static OSStatus STDMETHODCALLTYPE Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt64 inChangeAction, void *inChangeInfo);
static Boolean  STDMETHODCALLTYPE Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress);
static OSStatus STDMETHODCALLTYPE Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus STDMETHODCALLTYPE Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
static OSStatus STDMETHODCALLTYPE Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus STDMETHODCALLTYPE Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus STDMETHODCALLTYPE Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID);
static OSStatus STDMETHODCALLTYPE Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID);
static OSStatus STDMETHODCALLTYPE Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus STDMETHODCALLTYPE Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus STDMETHODCALLTYPE Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus STDMETHODCALLTYPE Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, AudioObjectID inStreamID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus STDMETHODCALLTYPE Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    Driver_QueryInterface,
    Driver_AddRef,
    Driver_Release,
    Driver_Initialize,
    Driver_CreateDevice,
    Driver_DestroyDevice,
    Driver_AddDeviceClient,
    Driver_RemoveDeviceClient,
    Driver_PerformDeviceConfigurationChange,
    Driver_AbortDeviceConfigurationChange,
    Driver_HasProperty,
    Driver_IsPropertySettable,
    Driver_GetPropertyDataSize,
    Driver_GetPropertyData,
    Driver_SetPropertyData,
    Driver_StartIO,
    Driver_StopIO,
    Driver_GetZeroTimeStamp,
    Driver_WillDoIOOperation,
    Driver_BeginIOOperation,
    Driver_DoIOOperation,
    Driver_EndIOOperation
};

static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;
static AudioServerPlugInDriverRef gDriverRef = &gDriverInterfacePtr;

void *MacLDACAudioFactory(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        Driver_AddRef(gDriverRef);
        return gDriverRef;
    }
    return NULL;
}

static HRESULT STDMETHODCALLTYPE Driver_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (!outInterface) return E_POINTER;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT hr = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        Driver_AddRef(inDriver);
        *outInterface = gDriverRef;
        hr = S_OK;
    } else {
        *outInterface = NULL;
    }
    CFRelease(requested);
    return hr;
}

static ULONG STDMETHODCALLTYPE Driver_AddRef(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    UInt32 count = ++gRefCount;
    pthread_mutex_unlock(&gStateMutex);
    return count;
}

static ULONG STDMETHODCALLTYPE Driver_Release(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    UInt32 count = (gRefCount > 0) ? --gRefCount : 0;
    pthread_mutex_unlock(&gStateMutex);
    return count;
}

static OSStatus STDMETHODCALLTYPE Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    gHost = inHost;
    update_host_ticks_per_frame();
    memset(gRingBuffer, 0, sizeof(gRingBuffer));
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDesc, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceID) {
    (void)inDriver; (void)inDesc; (void)inClientInfo; (void)outDeviceID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID) {
    (void)inDriver; (void)inDeviceID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus STDMETHODCALLTYPE Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inChangeInfo;
    if (inDeviceID != kObjectID_Device) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gStateMutex);
    if (inChangeAction != 0) {
        gSampleRate = (Float64)inChangeAction;
        update_host_ticks_per_frame();
        gClockSeed++;
        os_unfair_lock_lock(&gIOMutex);
        memset(gRingBuffer, 0, sizeof(gRingBuffer));
        gHasWrittenAudio = false;
        os_unfair_lock_unlock(&gIOMutex);
    }
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

// ============================================================================
// Properties
// ============================================================================

static Boolean PlugIn_HasProperty(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return (addr->mScope == kAudioObjectPropertyScopeGlobal && addr->mElement == kAudioObjectPropertyElementMain);
        default:
            return false;
    }
}

static Boolean Device_HasProperty(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockAlgorithm:
        case kAudioDevicePropertyClockIsStable:
        case kAudioDevicePropertyStreamConfiguration:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
            return true;
        default:
            return false;
    }
}

static Boolean Stream_HasProperty(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
    }
}

static Boolean Volume_HasProperty(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default:
            return false;
    }
}

static Boolean Mute_HasProperty(const AudioObjectPropertyAddress *addr) {
    switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
    }
}

static Boolean STDMETHODCALLTYPE Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress) {
    (void)inDriver; (void)inClientPID;
    if (!inAddress) return false;
    switch (inObjectID) {
        case kObjectID_PlugIn:        return PlugIn_HasProperty(inAddress);
        case kObjectID_Device:        return Device_HasProperty(inAddress);
        case kObjectID_Stream_Input:
        case kObjectID_Stream_Output: return Stream_HasProperty(inAddress);
        case kObjectID_Volume_Output: return Volume_HasProperty(inAddress);
        case kObjectID_Mute_Output:   return Mute_HasProperty(inAddress);
        default:                      return false;
    }
}

static OSStatus STDMETHODCALLTYPE Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable) {
    (void)inDriver; (void)inClientPID;
    if (!inAddress || !outIsSettable) return kAudioHardwareIllegalOperationError;
    *outIsSettable = false;

    if (inObjectID == kObjectID_Device && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        *outIsSettable = true;
    } else if ((inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) &&
               (inAddress->mSelector == kAudioStreamPropertyVirtualFormat ||
                inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        *outIsSettable = true;
    } else if (inObjectID == kObjectID_Volume_Output &&
               (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
                inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *outIsSettable = true;
    } else if (inObjectID == kObjectID_Mute_Output &&
               inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        *outIsSettable = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize) {
    (void)inDriver; (void)inClientPID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !outDataSize) return kAudioHardwareIllegalOperationError;

    switch (inObjectID) {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyManufacturer:
                case kAudioPlugInPropertyResourceBundle:
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                case kAudioPlugInPropertyDeviceList:
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioPlugInPropertyTranslateUIDToDevice:
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioDevicePropertyTransportType:
                case kAudioDevicePropertyClockDomain:
                case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertySafetyOffset:
                case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyZeroTimeStampPeriod:
                case kAudioDevicePropertyClockAlgorithm:
                case kAudioDevicePropertyClockIsStable:
                case kAudioDevicePropertyRelatedDevices:
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioDevicePropertyDeviceUID:
                case kAudioDevicePropertyModelUID:
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioDevicePropertyNominalSampleRate:
                    *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
                case kAudioDevicePropertyAvailableNominalSampleRates:
                    *outDataSize = (UInt32)(kNumSupportedSampleRates * sizeof(AudioValueRange));
                    return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) *outDataSize = sizeof(AudioObjectID);
                    else if (inAddress->mScope == kAudioObjectPropertyScopeOutput) *outDataSize = 3 * sizeof(AudioObjectID);
                    else *outDataSize = 4 * sizeof(AudioObjectID);
                    return kAudioHardwareNoError;
                case kAudioDevicePropertyStreams:
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput || inAddress->mScope == kAudioObjectPropertyScopeOutput)
                        *outDataSize = sizeof(AudioObjectID);
                    else
                        *outDataSize = 2 * sizeof(AudioObjectID);
                    return kAudioHardwareNoError;
                case kAudioObjectPropertyControlList:
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                        *outDataSize = 0;
                    } else {
                        *outDataSize = 2 * sizeof(AudioObjectID);
                    }
                    return kAudioHardwareNoError;
                case kAudioDevicePropertyStreamConfiguration:
                    *outDataSize = (UInt32)(offsetof(AudioBufferList, mBuffers[0]) + sizeof(AudioBuffer));
                    return kAudioHardwareNoError;
                case kAudioDevicePropertyPreferredChannelsForStereo:
                    *outDataSize = 2 * sizeof(UInt32);
                    return kAudioHardwareNoError;
                case kAudioDevicePropertyPreferredChannelLayout:
                    *outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions[0]) + kNumberOfChannels * sizeof(AudioChannelDescription));
                    return kAudioHardwareNoError;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Stream_Input:
        case kObjectID_Stream_Output:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection:
                case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel:
                case kAudioStreamPropertyLatency:
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return kAudioHardwareNoError;
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                    *outDataSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                    *outDataSize = (UInt32)(kNumSupportedSampleRates * sizeof(AudioStreamRangedDescription));
                    return kAudioHardwareNoError;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Volume_Output:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return kAudioHardwareNoError;
                case kAudioLevelControlPropertyScalarValue:
                case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
                case kAudioLevelControlPropertyDecibelRange:
                    *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Mute_Output:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioBooleanControlPropertyValue:
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return kAudioHardwareNoError;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        default:
            return kAudioHardwareBadObjectError;
    }
}

static OSStatus STDMETHODCALLTYPE Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inDriver; (void)inClientPID;
    if (!inAddress || !outDataSize || !outData) return kAudioHardwareIllegalOperationError;

    switch (inObjectID) {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                    *(AudioClassID *)outData = kAudioObjectClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyClass:
                    if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
                    *(AudioClassID *)outData = kAudioPlugInClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwner:
                    if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                    *(AudioObjectID *)outData = kAudioObjectUnknown;
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioObjectPropertyManufacturer:
                    if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                    *(CFStringRef *)outData = CFSTR(kDevice_Manufacturer);
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioPlugInPropertyResourceBundle:
                    if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
                    *(CFStringRef *)outData = CFSTR("");
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                case kAudioPlugInPropertyDeviceList:
                    if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                    *(AudioObjectID *)outData = kObjectID_Device;
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioPlugInPropertyTranslateUIDToDevice: {
                    if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                    if (inQualifierDataSize < sizeof(CFStringRef) || !inQualifierData) return kAudioHardwareBadPropertySizeError;
                    CFStringRef uid = *(const CFStringRef *)inQualifierData;
                    *(AudioObjectID *)outData = (uid && CFEqual(uid, CFSTR(kDevice_UID))) ? kObjectID_Device : kAudioObjectUnknown;
                    *outDataSize = sizeof(AudioObjectID);
                    return kAudioHardwareNoError;
                }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioObjectClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioDeviceClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_PlugIn;
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioObjectPropertyName:
                    *(CFStringRef *)outData = CFSTR(kDevice_Name);
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioObjectPropertyManufacturer:
                    *(CFStringRef *)outData = CFSTR(kDevice_Manufacturer);
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioDevicePropertyDeviceUID:
                    *(CFStringRef *)outData = CFSTR(kDevice_UID);
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioDevicePropertyModelUID:
                    *(CFStringRef *)outData = CFSTR(kDevice_ModelUID);
                    *outDataSize = sizeof(CFStringRef); return kAudioHardwareNoError;
                case kAudioDevicePropertyTransportType:
                    *(UInt32 *)outData = kAudioDeviceTransportTypeVirtual;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyRelatedDevices:
                    *(AudioObjectID *)outData = kObjectID_Device;
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioDevicePropertyClockDomain:
                    *(UInt32 *)outData = 0;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyDeviceIsAlive:
                    *(UInt32 *)outData = 1;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyDeviceIsRunning:
                    pthread_mutex_lock(&gStateMutex);
                    *(UInt32 *)outData = (gIOClientCount > 0) ? 1 : 0;
                    pthread_mutex_unlock(&gStateMutex);
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                    *(UInt32 *)outData = (inAddress->mScope == kAudioObjectPropertyScopeInput) ? 0 : 1;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyLatency:
                    *(UInt32 *)outData = 0;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertySafetyOffset:
                    *(UInt32 *)outData = kSafetyOffsetFrames;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyIsHidden:
                    *(UInt32 *)outData = 0;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyZeroTimeStampPeriod:
                    *(UInt32 *)outData = kZeroTimeStampPeriod;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyClockAlgorithm:
                    *(UInt32 *)outData = kAudioDeviceClockAlgorithmRaw;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyClockIsStable:
                    *(UInt32 *)outData = 1;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioDevicePropertyNominalSampleRate:
                    pthread_mutex_lock(&gStateMutex);
                    *(Float64 *)outData = gSampleRate;
                    pthread_mutex_unlock(&gStateMutex);
                    *outDataSize = sizeof(Float64); return kAudioHardwareNoError;
                case kAudioDevicePropertyAvailableNominalSampleRates: {
                    UInt32 maxItems = inDataSize / sizeof(AudioValueRange);
                    UInt32 count = (maxItems < kNumSupportedSampleRates) ? maxItems : (UInt32)kNumSupportedSampleRates;
                    AudioValueRange *ranges = (AudioValueRange *)outData;
                    for (UInt32 i = 0; i < count; i++) {
                        ranges[i].mMinimum = kSupportedSampleRates[i];
                        ranges[i].mMaximum = kSupportedSampleRates[i];
                    }
                    *outDataSize = count * sizeof(AudioValueRange);
                    return kAudioHardwareNoError;
                }
                case kAudioObjectPropertyOwnedObjects: {
                    AudioObjectID *ids = (AudioObjectID *)outData;
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                        ids[0] = kObjectID_Stream_Input;
                        *outDataSize = sizeof(AudioObjectID);
                    } else if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                        ids[0] = kObjectID_Stream_Output;
                        ids[1] = kObjectID_Volume_Output;
                        ids[2] = kObjectID_Mute_Output;
                        *outDataSize = 3 * sizeof(AudioObjectID);
                    } else {
                        ids[0] = kObjectID_Stream_Input;
                        ids[1] = kObjectID_Stream_Output;
                        ids[2] = kObjectID_Volume_Output;
                        ids[3] = kObjectID_Mute_Output;
                        *outDataSize = 4 * sizeof(AudioObjectID);
                    }
                    return kAudioHardwareNoError;
                }
                case kAudioDevicePropertyStreams: {
                    AudioObjectID *ids = (AudioObjectID *)outData;
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                        ids[0] = kObjectID_Stream_Input;
                        *outDataSize = sizeof(AudioObjectID);
                    } else if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                        ids[0] = kObjectID_Stream_Output;
                        *outDataSize = sizeof(AudioObjectID);
                    } else {
                        ids[0] = kObjectID_Stream_Input;
                        ids[1] = kObjectID_Stream_Output;
                        *outDataSize = 2 * sizeof(AudioObjectID);
                    }
                    return kAudioHardwareNoError;
                }
                case kAudioObjectPropertyControlList: {
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                        *outDataSize = 0;
                        return kAudioHardwareNoError;
                    }
                    AudioObjectID *ids = (AudioObjectID *)outData;
                    ids[0] = kObjectID_Volume_Output;
                    ids[1] = kObjectID_Mute_Output;
                    *outDataSize = 2 * sizeof(AudioObjectID);
                    return kAudioHardwareNoError;
                }
                case kAudioDevicePropertyStreamConfiguration: {
                    AudioBufferList *abl = (AudioBufferList *)outData;
                    abl->mNumberBuffers = 1;
                    abl->mBuffers[0].mNumberChannels = kNumberOfChannels;
                    abl->mBuffers[0].mDataByteSize = 0;
                    abl->mBuffers[0].mData = NULL;
                    *outDataSize = (UInt32)(offsetof(AudioBufferList, mBuffers[0]) + sizeof(AudioBuffer));
                    return kAudioHardwareNoError;
                }
                case kAudioDevicePropertyPreferredChannelsForStereo: {
                    UInt32 *ch = (UInt32 *)outData;
                    ch[0] = 1;
                    ch[1] = 2;
                    *outDataSize = 2 * sizeof(UInt32);
                    return kAudioHardwareNoError;
                }
                case kAudioDevicePropertyPreferredChannelLayout: {
                    AudioChannelLayout *acl = (AudioChannelLayout *)outData;
                    acl->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                    acl->mChannelBitmap = 0;
                    acl->mNumberChannelDescriptions = kNumberOfChannels;
                    for (UInt32 i = 0; i < kNumberOfChannels; i++) {
                        memset(&acl->mChannelDescriptions[i], 0, sizeof(AudioChannelDescription));
                        acl->mChannelDescriptions[i].mChannelLabel = (i == 0) ? kAudioChannelLabel_Left : kAudioChannelLabel_Right;
                    }
                    *outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions[0]) + kNumberOfChannels * sizeof(AudioChannelDescription));
                    return kAudioHardwareNoError;
                }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Stream_Input:
        case kObjectID_Stream_Output: {
            bool isInput = (inObjectID == kObjectID_Stream_Input);
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioObjectClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioStreamClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_Device;
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return kAudioHardwareNoError;
                case kAudioStreamPropertyIsActive:
                    *(UInt32 *)outData = 1;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioStreamPropertyDirection:
                    *(UInt32 *)outData = isInput ? 1 : 0;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioStreamPropertyTerminalType:
                    *(UInt32 *)outData = isInput ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeHeadphones;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioStreamPropertyStartingChannel:
                    *(UInt32 *)outData = 1;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioStreamPropertyLatency:
                    *(UInt32 *)outData = 0;
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                    pthread_mutex_lock(&gStateMutex);
                    fill_asbd((AudioStreamBasicDescription *)outData, gSampleRate);
                    pthread_mutex_unlock(&gStateMutex);
                    *outDataSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats: {
                    UInt32 maxItems = inDataSize / sizeof(AudioStreamRangedDescription);
                    UInt32 count = (maxItems < kNumSupportedSampleRates) ? maxItems : (UInt32)kNumSupportedSampleRates;
                    AudioStreamRangedDescription *descs = (AudioStreamRangedDescription *)outData;
                    for (UInt32 i = 0; i < count; i++) {
                        fill_asbd(&descs[i].mFormat, kSupportedSampleRates[i]);
                        descs[i].mSampleRateRange.mMinimum = kSupportedSampleRates[i];
                        descs[i].mSampleRateRange.mMaximum = kSupportedSampleRates[i];
                    }
                    *outDataSize = count * sizeof(AudioStreamRangedDescription);
                    return kAudioHardwareNoError;
                }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }
        }

        case kObjectID_Volume_Output:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioLevelControlClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioVolumeControlClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_Device;
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return kAudioHardwareNoError;
                case kAudioControlPropertyScope:
                    *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput;
                    *outDataSize = sizeof(AudioObjectPropertyScope); return kAudioHardwareNoError;
                case kAudioControlPropertyElement:
                    *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
                    *outDataSize = sizeof(AudioObjectPropertyElement); return kAudioHardwareNoError;
                case kAudioLevelControlPropertyScalarValue:
                    pthread_mutex_lock(&gStateMutex);
                    *(Float32 *)outData = gVolumeScalar;
                    pthread_mutex_unlock(&gStateMutex);
                    *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
                case kAudioLevelControlPropertyDecibelValue:
                    pthread_mutex_lock(&gStateMutex);
                    *(Float32 *)outData = scalar_to_db(gVolumeScalar);
                    pthread_mutex_unlock(&gStateMutex);
                    *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
                case kAudioLevelControlPropertyDecibelRange: {
                    AudioValueRange *r = (AudioValueRange *)outData;
                    r->mMinimum = kVolumeMinDB;
                    r->mMaximum = kVolumeMaxDB;
                    *outDataSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
                }
                case kAudioLevelControlPropertyConvertScalarToDecibels: {
                    Float32 s = *(Float32 *)outData;
                    *(Float32 *)outData = scalar_to_db(s);
                    *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
                }
                case kAudioLevelControlPropertyConvertDecibelsToScalar: {
                    Float32 db = *(Float32 *)outData;
                    *(Float32 *)outData = db_to_scalar(db);
                    *outDataSize = sizeof(Float32); return kAudioHardwareNoError;
                }
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Mute_Output:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioBooleanControlClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioMuteControlClassID;
                    *outDataSize = sizeof(AudioClassID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_Device;
                    *outDataSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return kAudioHardwareNoError;
                case kAudioControlPropertyScope:
                    *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput;
                    *outDataSize = sizeof(AudioObjectPropertyScope); return kAudioHardwareNoError;
                case kAudioControlPropertyElement:
                    *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
                    *outDataSize = sizeof(AudioObjectPropertyElement); return kAudioHardwareNoError;
                case kAudioBooleanControlPropertyValue:
                    pthread_mutex_lock(&gStateMutex);
                    *(UInt32 *)outData = gMuted ? 1 : 0;
                    pthread_mutex_unlock(&gStateMutex);
                    *outDataSize = sizeof(UInt32); return kAudioHardwareNoError;
                default:
                    return kAudioHardwareUnknownPropertyError;
            }

        default:
            return kAudioHardwareBadObjectError;
    }
}

static OSStatus STDMETHODCALLTYPE Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientPID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData) {
    (void)inDriver; (void)inClientPID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !inData) return kAudioHardwareIllegalOperationError;

    if (inObjectID == kObjectID_Device && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        Float64 newSR = *(const Float64 *)inData;
        bool valid = false;
        for (size_t i = 0; i < kNumSupportedSampleRates; i++) {
            if (fabs(newSR - kSupportedSampleRates[i]) < 1.0) { valid = true; newSR = kSupportedSampleRates[i]; break; }
        }
        if (!valid) return kAudioHardwareUnsupportedOperationError;
        if (gHost && gHost->RequestDeviceConfigurationChange) {
            return gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, (UInt64)newSR, NULL);
        }
        return kAudioHardwareNoError;
    }

    if ((inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) &&
        (inAddress->mSelector == kAudioStreamPropertyVirtualFormat ||
         inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription *req = (const AudioStreamBasicDescription *)inData;
        Float64 newSR = req->mSampleRate;
        bool valid = false;
        for (size_t i = 0; i < kNumSupportedSampleRates; i++) {
            if (fabs(newSR - kSupportedSampleRates[i]) < 1.0) { valid = true; newSR = kSupportedSampleRates[i]; break; }
        }
        if (!valid) return kAudioHardwareUnsupportedOperationError;
        if (gHost && gHost->RequestDeviceConfigurationChange) {
            return gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, (UInt64)newSR, NULL);
        }
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Volume_Output) {
        Float32 newScalar = gVolumeScalar;
        if (inAddress->mSelector == kAudioLevelControlPropertyScalarValue) {
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            newScalar = *(const Float32 *)inData;
        } else if (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue) {
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            newScalar = db_to_scalar(*(const Float32 *)inData);
        } else {
            return kAudioHardwareUnknownPropertyError;
        }
        if (newScalar < 0.0f) newScalar = 0.0f;
        if (newScalar > 1.0f) newScalar = 1.0f;

        pthread_mutex_lock(&gStateMutex);
        gVolumeScalar = newScalar;
        pthread_mutex_unlock(&gStateMutex);

        if (gHost && gHost->PropertiesChanged) {
            AudioObjectPropertyAddress changed[2] = {
                { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain }
            };
            gHost->PropertiesChanged(gHost, kObjectID_Volume_Output, 2, changed);
        }
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Mute_Output && inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        Boolean newMuted = (*(const UInt32 *)inData) != 0;
        pthread_mutex_lock(&gStateMutex);
        gMuted = newMuted;
        pthread_mutex_unlock(&gStateMutex);

        if (gHost && gHost->PropertiesChanged) {
            AudioObjectPropertyAddress changed = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            gHost->PropertiesChanged(gHost, kObjectID_Mute_Output, 1, &changed);
        }
        return kAudioHardwareNoError;
    }

    return kAudioHardwareUnsupportedOperationError;
}

// ============================================================================
// Real-Time IO & Sample-Time Loopback Ring Buffer
// ============================================================================

static OSStatus STDMETHODCALLTYPE Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    if (inDeviceID != kObjectID_Device) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gStateMutex);
    if (gIOClientCount == 0) {
        update_host_ticks_per_frame();
        gClockAnchorHostTime = mach_absolute_time();
        os_unfair_lock_lock(&gIOMutex);
        memset(gRingBuffer, 0, sizeof(gRingBuffer));
        gHasWrittenAudio = false;
        gLastWriteEndSample = 0;
        os_unfair_lock_unlock(&gIOMutex);
    }
    gIOClientCount++;
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    if (inDeviceID != kObjectID_Device) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gStateMutex);
    if (gIOClientCount > 0) gIOClientCount--;
    if (gIOClientCount == 0) {
        os_unfair_lock_lock(&gIOMutex);
        memset(gRingBuffer, 0, sizeof(gRingBuffer));
        gHasWrittenAudio = false;
        os_unfair_lock_unlock(&gIOMutex);
    }
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)inDriver; (void)inClientID;
    if (inDeviceID != kObjectID_Device) return kAudioHardwareBadObjectError;

    UInt64 now = mach_absolute_time();
    Float64 ticksPerPeriod = (Float64)kZeroTimeStampPeriod * gHostTicksPerFrame;
    UInt64 elapsedTicks = (now > gClockAnchorHostTime) ? (now - gClockAnchorHostTime) : 0;
    UInt64 periods = (UInt64)((Float64)elapsedTicks / ticksPerPeriod);

    *outSampleTime = (Float64)(periods * kZeroTimeStampPeriod);
    *outHostTime   = gClockAnchorHostTime + (UInt64)((Float64)periods * ticksPerPeriod);
    *outSeed       = gClockSeed;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace) {
    (void)inDriver; (void)inDeviceID; (void)inClientID;
    *outWillDo = false;
    *outWillDoInPlace = true;

    if (inOperationID == kAudioServerPlugInIOOperationWriteMix ||
        inOperationID == kAudioServerPlugInIOOperationReadInput) {
        *outWillDo = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, AudioObjectID inStreamID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer) {
    (void)inDriver; (void)inDeviceID; (void)inStreamID; (void)inClientID; (void)ioSecondaryBuffer;
    if (!ioMainBuffer || !inIOCycleInfo || inIOBufferFrameSize == 0) return kAudioHardwareNoError;

    Float32 *buf = (Float32 *)ioMainBuffer;

    if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        UInt64 startSample = (UInt64)llround(inIOCycleInfo->mOutputTime.mSampleTime);
        // Bit-perfect unity pass-through when unmuted; volume scalar is synced 2-way with
        // MacLDACPlayer & WH-1000XM4 hardware AVRCP Absolute Volume (zero double attenuation!)
        Float32 gain = gMuted ? 0.0f : 1.0f;

        os_unfair_lock_lock(&gIOMutex);
        for (UInt32 f = 0; f < inIOBufferFrameSize; f++) {
            UInt64 slot = ((startSample + f) & (kRingBufferFrames - 1u)) * kNumberOfChannels;
            if (gain == 1.0f) {
                gRingBuffer[slot]     = buf[f * 2];
                gRingBuffer[slot + 1] = buf[f * 2 + 1];
            } else if (gain == 0.0f) {
                gRingBuffer[slot]     = 0.0f;
                gRingBuffer[slot + 1] = 0.0f;
            } else {
                gRingBuffer[slot]     = buf[f * 2] * gain;
                gRingBuffer[slot + 1] = buf[f * 2 + 1] * gain;
            }
        }
        gLastWriteEndSample = startSample + inIOBufferFrameSize;
        gHasWrittenAudio = true;
        os_unfair_lock_unlock(&gIOMutex);
    } else if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
        UInt64 startSample = (UInt64)llround(inIOCycleInfo->mInputTime.mSampleTime);

        os_unfair_lock_lock(&gIOMutex);
        bool validWindow = gHasWrittenAudio &&
                           (startSample + inIOBufferFrameSize <= gLastWriteEndSample) &&
                           (gLastWriteEndSample - startSample < kRingBufferFrames);

        if (validWindow) {
            for (UInt32 f = 0; f < inIOBufferFrameSize; f++) {
                UInt64 slot = ((startSample + f) & (kRingBufferFrames - 1u)) * kNumberOfChannels;
                buf[f * 2]     = gRingBuffer[slot];
                buf[f * 2 + 1] = gRingBuffer[slot + 1];
            }
        } else {
            memset(buf, 0, inIOBufferFrameSize * kNumberOfChannels * sizeof(Float32));
        }
        os_unfair_lock_unlock(&gIOMutex);
    }

    return kAudioHardwareNoError;
}

static OSStatus STDMETHODCALLTYPE Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}
