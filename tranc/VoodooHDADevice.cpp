// MCP TEST
#include "License.h"

//#include "GitCommit.h"
#include "VoodooHDADevice.h"
#include "VoodooHDAFramebufferNotifier.h"
#include "VoodooHDAEngine.h"
#include "Tables.h"
#include "Models.h"
#include "Common.h"
#include "Verbs.h"
#include "OssCompat.h"
#include "AppleALCPinConfigs.h"

#include "Shared.h"

#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>

#include <kern/locks.h>

#ifdef TIGER
#include "TigerAdditionals.h"
#endif

#define HDAC_REVISION "20120126_0002"

/* vhda-pm 3.7.5d2: runtime knobs (sysctl debug.vhda_pm.*).  enable defaults to 0: the build behaves like 3.7.5d1. */
static volatile int gPmEnable = 0;	/* 1 = idle AFG D3, 2 = also unused widgets D3 while awake */
static volatile int gPmIdleMs = 3000;
static volatile int gPmDepopMs = 100;	/* Linux hda_set_power_state(): 100 ms before D3 ("click noise at power-down") */
static VoodooHDADevice *gPmDev = NULL;

#define LOCK()		lock(__FUNCTION__)
#define UNLOCK()	unlock(__FUNCTION__)

#define super IOAudioDevice
OSDefineMetaClassAndStructors(VoodooHDADevice, IOAudioDevice)

	//#if __LP64__
#define MSG_BUFFER_SIZE 262140
	//#else
	//#define MSG_BUFFER_SIZE 65535
	//#endif

#define kVoodooHDAVerboseLevelKey "VoodooHDAVerboseLevel"

// cue8chalk: added to allow for the volume change fix to be controlled from the plist
#define kVoodooHDAEnableVolumeChangeFixKey "VoodooHDAEnableVolumeChangeFix"
#define kVoodooHDAEnableHalfVolumeFixKey "VoodooHDAEnableHalfVolumeFix"
// VertexBZ: added to allow for the Mic and Mute fixes to be controlled from the plist
#define kVoodooHDAEnableHalfMicVolumeFixKey "VoodooHDAEnableHalfMicVolumeFix"
#define kVoodooHDAEnableMuteFixKey "VoodooHDAEnableMuteFix"
#define kVoodooHDAAllowMSI "AllowMSI"
#define kDisableInputMonitor "DisableInputMonitor"

/*
 * AMD HDMI controller policy.
 *
 * Matching is dynamic: VoodooHDA-HDMI attaches to AMD/ATI PCI HDA functions
 * by vendor 0x1002 + class 0x0403, then the runtime HDMI policy uses the
 * *framebuffer GPU function* to decide the safest connector strategy.  Do not
 * rely on marketing names or a short HDMI-audio IOPCIMatch list.
 *
 * Target families:
 *   - Polaris RX4xx/RX5xx: RX460, RX470, RX480, RX550, RX560, RX570, RX580
 *   - Vega: Vega56, Vega64, AMD Radeon VII/Vega20
 *   - Navi/RDNA1: RX5500/XT, RX5600/XT, RX5700/XT
 *   - Navi/RDNA2: RX6600/XT, RX6650/XT, RX6700/XT, RX6750/XT, RX6800/XT,
 *                 RX6900/XT, RX6950/XT
 *
 * Polaris boards are the risky legacy group: they often report stale/cached
 * ELD on several HDA pins and may black-screen if the framebuffer audio pipe
 * is touched too early or disabled during runtime.  Do not trust one guessed
 * physical pin on this group: keep one CoreAudio output visible, but mirror the
 * stream setup to the other candidate pins so the real route is not hidden.
 *
 * Vega/Radeon VII/RDNA1/RDNA2 use the EDID/framebuffer-driven path.  The RX6600
 * path is known-good and must be preserved.
 */
static inline bool isAmdLegacyPolarisHdaController(UInt32 packedControllerId)
{
  UInt16 vendor = packedControllerId & 0xffff;
  UInt16 device = (packedControllerId >> 16) & 0xffff;
  if (vendor != ATI_VENDORID)
    return false;
  switch (device) {
    case 0xaae0: /* Baffin/Polaris-era HDMI/DP audio */
    case 0xab00: /* Baffin/Polaris alternate HDMI/DP audio */
    case 0xaaf0: /* Ellesmere/Polaris HDMI/DP audio */
    case 0xaaf8: /* Ellesmere/Polaris alternate HDMI/DP audio */
      return true;
    default:
      return false;
  }
}

static inline VoodooHDAAMDGPUFamily classifyAmdGpuDeviceForHDAPolicy(UInt16 gpuDeviceId)
{
  if ((gpuDeviceId & 0xFF00) == 0x6700 ||
      (gpuDeviceId & 0xFF00) == 0x6F00 ||
      (gpuDeviceId & 0xFFF0) == 0x6980 ||
      (gpuDeviceId & 0xFFF0) == 0x6990)
    return kVoodooHDAAMDGPUClassicPolaris;
  
  if ((gpuDeviceId & 0xFFF0) == 0x6860 ||
      (gpuDeviceId & 0xFFF0) == 0x6870 ||
      (gpuDeviceId & 0xFFF0) == 0x69A0)
    return kVoodooHDAAMDGPUVega;
  
  if ((gpuDeviceId & 0xFFF0) == 0x66A0)
    return kVoodooHDAAMDGPUVega20RadeonVII;
  
  if ((gpuDeviceId & 0xFF00) == 0x7300 ||
      (gpuDeviceId & 0xFF00) == 0x7400)
    return kVoodooHDAAMDGPUModernNavi;
  
  return kVoodooHDAAMDGPUGenericAMD;
}

static inline const char *amdGpuFamilyNameForHDAPolicy(VoodooHDAAMDGPUFamily family)
{
  switch (family) {
    case kVoodooHDAAMDGPUClassicPolaris: return "Polaris RX4xx/RX5xx";
    case kVoodooHDAAMDGPUVega: return "Vega56/Vega64";
    case kVoodooHDAAMDGPUVega20RadeonVII: return "AMD Radeon VII / Vega20";
    case kVoodooHDAAMDGPUModernNavi: return "Navi/RDNA RX5xxx/RX6xxx";
    case kVoodooHDAAMDGPUGenericAMD: return "Generic AMD HDMI";
    default: return "Unknown AMD HDMI";
  }
}

static const char *setHDMIEngineDisplayName(VoodooHDAFramebufferNotifier *notifier, VoodooHDADevice::HDMIEngineSlot *slot, bool includePin)
{
  const char* name = "VoodooHDA";
  bool findFamily = false;
  VoodooHDAAMDGPUFamily family = kVoodooHDAAMDGPUUnknown;
  UInt16 gpuDeviceId = 0;
  if (notifier) {
    findFamily = notifier->detectedAMDGPUFamily(&family, &gpuDeviceId);
  } else {
    IOLog("VoodooHDA setHDMIEngineDisplayName: no notifier\n");
  }
  if (findFamily) {
    name = amdGpuFamilyNameForHDAPolicy(family);
  }
  
  if (includePin && slot && slot->engine && slot->pinNid >= 0) {
    snprintf(slot->engine->mPortNameBuf, sizeof(slot->engine->mPortNameBuf),
             "%s Audio P%d", name, slot->pinNid);
  } else {
    snprintf(slot->engine->mPortNameBuf, sizeof(slot->engine->mPortNameBuf),
             "%s Audio", name);
  }
  slot->engine->mPortName = slot->engine->mPortNameBuf;
  slot->engine->mPortType = kIOAudioDeviceTransportTypeHdmi;
  return slot->engine->mPortName;
}

static bool detectSiblingAmdGpuForHDAPolicy(IOPCIDevice *hdaDevice,
                                            VoodooHDAAMDGPUFamily *outFamily,
                                            UInt16 *outDeviceId)
{
  if (outFamily)
    *outFamily = kVoodooHDAAMDGPUUnknown;
  if (outDeviceId)
    *outDeviceId = 0;
  if (!hdaDevice)
    return false;
  
  IOService *parent = hdaDevice->getProvider();
  if (!parent)
    return false;
  
  OSIterator *iter = parent->getChildIterator(gIOServicePlane);
  if (!iter)
    return false;
  
  IOService *child;
  while ((child = OSDynamicCast(IOService, iter->getNextObject()))) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, child);
    if (!pci || pci == hdaDevice)
      continue;
    if (pci->configRead16(kIOPCIConfigVendorID) != ATI_VENDORID)
      continue;
    if (pci->getFunctionNumber() != 0)
      continue;
    
    UInt16 gpuDeviceId = pci->configRead16(kIOPCIConfigDeviceID);
    IOLog("gpuDeviceId=%x\n", gpuDeviceId);
    VoodooHDAAMDGPUFamily family = classifyAmdGpuDeviceForHDAPolicy(gpuDeviceId);
    IOLog("family=%x\n", family);
    if (outFamily)
      *outFamily = family;
    if (outDeviceId)
      *outDeviceId = gpuDeviceId;
    iter->release();
    return true;
  }
  
  iter->release();
  return false;
}

bool VoodooHDADevice::init(OSDictionary *dict)
{
	OSNumber *verboseLevelNum;
	OSBoolean *osBool;
	uint32_t boot_arg;
	extern kmod_info_t kmod_info;
	mVerbose = 0;
	mFBNotifier = NULL;
	mNotificationObj = NULL;
	mNumHDMIEngines = 0;
	bzero(mHDMIEngines, sizeof(mHDMIEngines));
	mLateProbeMode = 0;
	mLateProbeTicks = 0;
	mChannelsCap = 0;
	mLateProbing = false;
	mStarted = false;
	mRelinksLeft = 2;
	mLateSkipped = 0;
	mIntelSinkMask = 0;
	mIntelDefer = 0;
	mLateTick = 0;
	mSendRetries = 0;
	mSendQuiet = false;
	mUnshareMoved = 0;
	bzero(mChanStarts, sizeof(mChanStarts));
	mIntelSinkText[0] = 0;
	bzero(mSlotActRet, sizeof(mSlotActRet));
	mRelinkAt = 135;	/* 30 s into the 5 min window */
	mRelinkSkipLogged = false;
	mHwSuspended = false;
	mPmTimer = NULL;
	mPmIdle = mPmSusp = mPmWakeReq = mPmNodesDown = false;
	mPmStarting = 0;
	mPmLastNs = 0;
	mPmEntries = mPmWakes = mPmFails = mPmNodeCnt = 0;
	mSleepFix = true;
	mPollTick = 0;
	mX3lFix = true;
	boot_arg = 1;
	if (PE_parse_boot_argn("vhda-x3l", &boot_arg, sizeof boot_arg) && boot_arg == 0)
		mX3lFix = false;
	boot_arg = 1;
	if (PE_parse_boot_argn("vhda-sleepfix", &boot_arg, sizeof boot_arg) && boot_arg == 0)
		mSleepFix = false;
	mMicLedAllowed = true;	/* micmute-led x3m: vhda-micled=0 = the LED action is refused, no LED verb is ever sent */
	mMicLedDirty = false;
	mMicLedMode = mMicLedState = 0;
	mMicLedSets = 0;
	bzero(mMicLedSaved, sizeof(mMicLedSaved));
	bzero(mMicLedOrig, sizeof(mMicLedOrig));
	bzero(mMicLedReply, sizeof(mMicLedReply));
	boot_arg = 1;
	if (PE_parse_boot_argn("vhda-micled", &boot_arg, sizeof boot_arg) && boot_arg == 0)
		mMicLedAllowed = false;
	boot_arg = 0;
	if (PE_parse_boot_argn("vhda-lateprobe", &boot_arg, sizeof boot_arg))
		mLateProbeMode = (boot_arg > 3U) ? 3U : boot_arg;
	else if (PE_parse_boot_argn("-vhdalateprobe", &boot_arg, sizeof boot_arg))
		mLateProbeMode = 1U;
	if (mLateProbeMode)
		IOLog("VoodooHDA HDMI: late codec probe enabled, mode %u\n", (unsigned)mLateProbeMode);
//	IOLog("VoodooHDA DBG: init() called, dict=%p\n", dict);
	if (!super::init(dict)) {
		IOLog("VoodooHDA DBG: super::init() FAILED\n");
		return false;
	}
//	IOLog("VoodooHDA DBG: super::init() OK, version=%s \n", kmod_info.version);

	dumpMsg("Loading VoodooHDA %s (based on hdac version " HDAC_REVISION ")\n", kmod_info.version);
	
//	ASSERT(dict);
	verboseLevelNum = OSDynamicCast(OSNumber, dict->getObject(kVoodooHDAVerboseLevelKey));
	if (verboseLevelNum)
		mVerbose = verboseLevelNum->unsigned32BitValue();
	else
		mVerbose = 0;

	if (!mVerbose && PE_parse_boot_argn("-voodoohda-verbose", &boot_arg, sizeof(uint8_t)))
		mVerbose = 1;
	else if (PE_parse_boot_argn("voodoohda-verbosity", &boot_arg, sizeof boot_arg))
		mVerbose = boot_arg;

	mMessageLock = IOLockAlloc();

	logMsg("VoodooHDADevice[%p]::init\n", this);

	// cue8chalk: read flag for volume change fix
	// TODO - when VoodooHDA properly supports multiple devices (at least on my system - lol)
	// make this a per-device setting (tied to vid/did)
	osBool = OSDynamicCast(OSBoolean, dict->getObject(kVoodooHDAEnableVolumeChangeFixKey));
	if (osBool) {
		mEnableVolumeChangeFix = (bool)osBool->getValue();
	} else {
		mEnableVolumeChangeFix = false;
	}
	
	// Half volume slider fix
	osBool = OSDynamicCast(OSBoolean, dict->getObject(kVoodooHDAEnableHalfVolumeFixKey));
	if (osBool) {
		mEnableHalfVolumeFix = (bool)osBool->getValue();
	} else {
		mEnableHalfVolumeFix = false;
	}
    
    // VertexBZ: Half Mic volume slider fix
    osBool = OSDynamicCast(OSBoolean, dict->getObject(kVoodooHDAEnableHalfMicVolumeFixKey));
	if (osBool) {
		mEnableHalfMicVolumeFix = (bool)osBool->getValue();
	} else {
		mEnableHalfMicVolumeFix = false;
	}
    
    // VertexBZ: Mute fix
    osBool = OSDynamicCast(OSBoolean, dict->getObject(kVoodooHDAEnableMuteFixKey));
	if (osBool) {
		mEnableMuteFix = (bool)osBool->getValue();
	} else {
		mEnableMuteFix = false;
	} 

//Slice - some chipsets needed Inhibit Cache
	osBool = OSDynamicCast(OSBoolean, dict->getObject("InhibitCache"));
	if (osBool) {
		mInhibitCache = (bool)osBool->getValue();
	} else {
		mInhibitCache = false;
	}
  
  //DisableInputMonitor
	osBool = OSDynamicCast(OSBoolean, dict->getObject("DisableInputMonitor"));
	if (osBool) {
		mDisableInputMonitor = (bool)osBool->getValue();
	} else {
		mDisableInputMonitor = false;
	}
  

	osBool = OSDynamicCast(OSBoolean, dict->getObject("Vectorize"));
	if (osBool) {
		vectorize = (bool)osBool->getValue();
	} else {
		vectorize = true;
	}

	verboseLevelNum = OSDynamicCast(OSNumber, dict->getObject("Noise"));
	if (verboseLevelNum)
		noiseLevel = verboseLevelNum->unsigned32BitValue();
	else
		noiseLevel = 0;

	verboseLevelNum = OSDynamicCast(OSNumber, dict->getObject("Boost"));
	if (verboseLevelNum)
		Boost = verboseLevelNum->unsigned32BitValue();
	else
		Boost = 0;

	/* vhda-d4: internal-speaker loudness stage, half-dB steps, hard-capped at +9 dB; 0 = off */
	verboseLevelNum = OSDynamicCast(OSNumber, dict->getObject("SpeakerGainHalfDB"));
	mSpkGainHalfDB = verboseLevelNum ? verboseLevelNum->unsigned32BitValue() : 0;
	if (mSpkGainHalfDB > 18)
		mSpkGainHalfDB = 18;

	osBool = OSDynamicCast(OSBoolean, dict->getObject(kVoodooHDAAllowMSI));
	mAllowMSI = (osBool ? osBool->isTrue() : true);

	mLock = IOLockAlloc();

	mUnsolqState = HDAC_UNSOLQ_READY;

	mActionHandler = (IOCommandGate::Action) &VoodooHDADevice::handleAction;
	if (!mActionHandler) {
		IOLog("VoodooHDA DBG: mActionHandler is NULL\n");
		errorMsg("error: couldn't cast command gate action handler\n");
		return false;
	}

	nSliderTabsCount = 0;
	mPrefPanelMemoryBufSize = 0;
	mPrefPanelMemoryBuf = 0;

	IOLog("VoodooHDA DBG: init() returning true\n");
	return true;
}

#define	PCI_CLASS_MULTI				0x04
#define PCI_SUBCLASS_MULTI_HDA		0x03

void VoodooHDADevice::initMixerDefaultValues(void)
{
	OSDictionary *MixerValues = 0;
	OSNumber *tmpNumber = 0;
	UInt16 tmpUI16 = 0;
	int index;
	OSString *tmpString = 0;
//	int MixValueCount = sizeof(MixerValueNamesBind) / sizeof(MixerValueName);
	
	MixerValues = OSDynamicCast(OSDictionary, getProperty("MixerValues"));

	for(int i=0; i<SOUND_MIXER_NRDEVICES; i++){
						
		tmpUI16 = MixerValueNamesBind[i].initValue;
	
		
		if(MixerValues && MixerValueNamesBind[i].name != 0 && MixerValueNamesBind[i].name[0] != 0) {
			tmpNumber = OSDynamicCast(OSNumber, MixerValues->getObject(MixerValueNamesBind[i].name));
			if (tmpNumber) {
				tmpUI16 = tmpNumber->unsigned16BitValue();
			} else {
				tmpString = OSDynamicCast(OSString, MixerValues->getObject(MixerValueNamesBind[i].name));
				if(tmpString) {
					long unsigned int jj = 0;
					int jjj = 0;
					if(sscanf(tmpString->getCStringNoCopy(), "0x%08lx", &jj)) {
						tmpUI16 = jj;
					}else if(sscanf(tmpString->getCStringNoCopy(), "%4d", &jjj)){
						tmpUI16 = jjj;
					}
				}
			}
		}
		//logMsg("Item %d init %d, index %d\n", i , tmpUI16, MixerValueNamesBind[i].index);
	
		
		index = MixerValueNamesBind[i].index;
		if(index >= 0 && index < SOUND_MIXER_NRDEVICES) 
			mMixerDefaults[index] = tmpUI16;
	}
}

IOService *VoodooHDADevice::probe(IOService *provider, SInt32 *score)
{
	IOService *result;
	UInt16 vendorId, deviceId, subVendorId, subDeviceId;
//	UInt32 classCode;
//	UInt8 devClass, subClass;
//	bool contIsGeneric = false;
	int n;
	uint32_t boot_arg;

	IOLog("VoodooHDA DBG: probe() called, provider=%p score=%d\n", provider, score ? *score : -1);

	result = super::probe(provider, score);
	if (result != static_cast<IOService*>(this)) {
		IOLog("VoodooHDA DBG: super::probe() FAILED, result=%p this=%p\n", result, this);
		return result;
	}
	IOLog("VoodooHDA DBG: super::probe() OK\n");
	
	initMixerDefaultValues();
	
//Slice	
	OSDictionary *tmpDict = 0;
	OSIterator *iter = 0;
	const OSSymbol *dictKey = 0;
	OSNumber *tmpNumber = 0;
	UInt32 tmpUI32 = 0;
	OSString *tmpString = 0;
	OSArray *tmpArray = 0;
	UInt32 tmpUIArray[HDA_MAX_CONNS];
	UInt32 nArrayCount = 0;
//	UInt32 j = 0;
	
	NodesToPatch = OSDynamicCast(OSArray, getProperty("NodesToPatch"));
	if(NodesToPatch){
		NumNodes = NodesToPatch->getCount();
		for(int i=0; i<NumNodes; i++){
			NodesToPatchArray[i].Enable = 0;
			NodesToPatchArray[i].cad = 0;
			tmpDict = OSDynamicCast(OSDictionary, NodesToPatch->getObject(i)); 
			iter = OSCollectionIterator::withCollection(tmpDict);
			if (iter) {
				while ((dictKey = (const OSSymbol *)iter->getNextObject())) {
					nArrayCount = 0;
					tmpArray = OSDynamicCast(OSArray, tmpDict->getObject(dictKey));
					if(tmpArray) {
						//logMsg("Array (%d) ", tmpArray->getCount());
						for(unsigned int arrayIndex = 0; arrayIndex < tmpArray->getCount(); arrayIndex++) {
							tmpNumber = OSDynamicCast(OSNumber, tmpArray->getObject(arrayIndex));
							if (tmpNumber) {
								tmpUI32 = tmpNumber->unsigned32BitValue();
							} else {
								tmpString = OSDynamicCast(OSString, tmpArray->getObject(arrayIndex));
								if(tmpString) {
									long unsigned int jj = 0;
									int jjj = 0;
									if(sscanf(tmpString->getCStringNoCopy(), "0x%08lx", &jj)) {
										tmpUI32 = static_cast<UInt32>(jj);
									}else if(sscanf(tmpString->getCStringNoCopy(), "%4d", &jjj)){
										tmpUI32 = jjj;
									}
								}
							}
							tmpUIArray[nArrayCount]= tmpUI32;
							nArrayCount++;
							
							//logMsg("%d ", tmpUI32);
						}
						//logMsg("\n");
					}else{
					
						tmpNumber = OSDynamicCast(OSNumber, tmpDict->getObject(dictKey));
						if (tmpNumber) {
							tmpUI32 = tmpNumber->unsigned32BitValue();
							tmpUIArray[0]= tmpUI32;
							nArrayCount = 1;
						} else {
							tmpString = OSDynamicCast(OSString, tmpDict->getObject(dictKey));
							long unsigned int jj = 0;
							if(sscanf(tmpString->getCStringNoCopy(), "0x%08lx", &jj)) {
								tmpUI32 = static_cast<UInt32>(jj);
								tmpUIArray[0]= tmpUI32;
								nArrayCount = 1;
							}
						}
					}
					tmpString = OSString::withCString(dictKey->getCStringNoCopy());
					if(tmpString->isEqualTo("Node")){
						if(tmpUI32 == 0) 
							break;
						NodesToPatchArray[i].Node = tmpUI32;
					} else if (tmpString->isEqualTo("Config")){
						NodesToPatchArray[i].Config = tmpUI32;
						NodesToPatchArray[i].Enable |= 0x1;
					} else if (tmpString->isEqualTo("Conns")){
						for(unsigned int arrayIndex = 0; arrayIndex < nArrayCount; arrayIndex++) {
							NodesToPatchArray[i].Conns[arrayIndex] = tmpUIArray[arrayIndex];
						}
						NodesToPatchArray[i].nConns = nArrayCount;
						NodesToPatchArray[i].Enable |= 0x2;
					} else if (tmpString->isEqualTo("Type")){
						NodesToPatchArray[i].Type = tmpUI32;
						NodesToPatchArray[i].Enable |= 0x4;
					} else if (tmpString->isEqualTo("Cap")){
						NodesToPatchArray[i].Cap = tmpUI32;
						NodesToPatchArray[i].Enable |= 0x8;
					} else if (tmpString->isEqualTo("Enable")) {
						NodesToPatchArray[i].bEnabledWidget = tmpUI32;
						NodesToPatchArray[i].Enable |= 0x10;
					} else if (tmpString->isEqualTo("Control")) {
						NodesToPatchArray[i].Control = tmpUI32;
						NodesToPatchArray[i].Enable |= 0x20;
					} else if (tmpString->isEqualTo("Codec")) {
						//Codec по умолчанию = 0
						NodesToPatchArray[i].cad = tmpUI32;
					} else if (tmpString->isEqualTo("Select")) {
						NodesToPatchArray[i].nSel = tmpUI32;
						NodesToPatchArray[i].Enable |= 0x40;
					} else if (tmpString->isEqualTo("DAC")) {
						NodesToPatchArray[i].favoritDAC = tmpUI32;
						NodesToPatchArray[i].Enable |= 0x80;
					} else if (tmpString->isEqualTo("SwitchCh")) {
						//Меняем левый канал на правый для входных данных
						mSwitchCh = true;
					}
					
				}
			}
		}
	}
// Temporary trace
	dumpMsg("VHD %d nodes patching \n", NumNodes);
#if __LP64__
    for(int i=0; i<NumNodes; i++){
        dumpMsg("VHD Codec=%d Node=%d Config=%08lx Conns=%ld Type=%d\n", NodesToPatchArray[i].cad, NodesToPatchArray[i].Node,
                (long unsigned int)NodesToPatchArray[i].Config, (long int)NodesToPatchArray[i].Conns, 
				(int)NodesToPatchArray[i].Type);
    }
#else
    for(int i=0; i<NumNodes; i++){
        dumpMsg("VHD Codec=%d Node=%d Config=%08lx Conns=%d Type=%d\n", (int)NodesToPatchArray[i].cad, (int)NodesToPatchArray[i].Node,
                NodesToPatchArray[i].Config, (int)NodesToPatchArray[i].Conns, (int)NodesToPatchArray[i].Type);
    }
#endif//	
	mPciNub = OSDynamicCast(IOPCIDevice, provider);
	if (!mPciNub) {
		IOLog("VoodooHDA DBG: cast to IOPCIDevice FAILED\n");
		errorMsg("error: couldn't cast provider to IOPCIDevice\n");
		return NULL;
	}
	IOLog("VoodooHDA DBG: mPciNub=%p, opening...\n", mPciNub);
	if (!mPciNub->open(this)) {
		IOLog("VoodooHDA DBG: mPciNub->open() FAILED\n");
		errorMsg("error: couldn't open PCI device\n");
		mPciNub = NULL;
		return NULL;
	}
	IOLog("VoodooHDA DBG: PCI device opened OK\n");
/*
	classCode = mPciNub->configRead32(kIOPCIConfigClassCode & 0xfc) >> 8;
	subClass = (classCode >> 8) & 0xff;
	devClass = (classCode >> 16) & 0xff;
	if ((devClass != PCI_CLASS_MULTI) || (subClass != PCI_SUBCLASS_MULTI_HDA)) {
		result = NULL;
		goto done;
	}*/ //Slice - do not check class code twice, it is performed by IOKit

	vendorId = mPciNub->configRead16(kIOPCIConfigVendorID);
	deviceId = mPciNub->configRead16(kIOPCIConfigDeviceID);
	mDeviceId = (deviceId << 16) | vendorId;
	for (n = 0; gControllerList[n].name; n++) {
		if (gControllerList[n].model == mDeviceId)
			break;
		else if (HDA_DEV_MATCH(gControllerList[n].model, mDeviceId)) {
//			contIsGeneric = true;
			break;
		}
	}
	mControllerName = gControllerList[n].name;
	if (!mControllerName)
		mControllerName = "Generic";

	IOLog("VoodooHDA DBG: Controller: %s (vendor=%04x device=%04x)\n", mControllerName, vendorId, deviceId);
	errorMsg("Controller: %s (vendor ID: %04x, device ID: %04x)\n", mControllerName, vendorId, deviceId);

	/* Beat AppleGFXHDA for AMD/ATI HDMI audio — VoodooHDA programs
	 * GPU AZ registers directly via MMIO to enable audio pipeline. */
	if (vendorId == 0x1002 && score)
		*score = 5000000;
	else if (score && PE_parse_boot_argn("voodoohda-probe-score", &boot_arg, sizeof boot_arg))
		*score = static_cast<int>(boot_arg);

	subVendorId = mPciNub->configRead16(kIOPCIConfigSubSystemVendorID);
	subDeviceId = mPciNub->configRead16(kIOPCIConfigSubSystemID);
	mSubDeviceId = (subDeviceId << 16) | subVendorId;
	if (mSubDeviceId == HP_NX6325_SUBVENDORX)
		mSubDeviceId = HP_NX6325_SUBVENDOR;

	mLayoutId = 0;
	/* voodoo-layout-id is set by bootloader (OpenCore DeviceProperties);
	   layout-id on the PCI device may be overwritten by AppleHDA or the system */
	OSData *layoutData = OSDynamicCast(OSData, mPciNub->getProperty("voodoo-layout-id"));
	if (layoutData && layoutData->getLength() >= sizeof(UInt32))
		mLayoutId = *(const UInt32 *)layoutData->getBytesNoCopy();
	if (PE_parse_boot_argn("voodoo-layout-id", &boot_arg, sizeof boot_arg))
		mLayoutId = boot_arg;
	IOLog("VoodooHDA DBG: voodoo-layout-id -> mLayoutId=%u\n", (unsigned)mLayoutId);
	if (mLayoutId == 0) {
		layoutData = OSDynamicCast(OSData, mPciNub->getProperty("layout-id"));
		if (layoutData && layoutData->getLength() >= sizeof(UInt32))
			mLayoutId = *(const UInt32 *)layoutData->getBytesNoCopy();
		IOLog("VoodooHDA DBG: layout-id -> mLayoutId=%u\n", (unsigned)mLayoutId);
	}
	if (mLayoutId == 0) {
		OSNumber *layoutNum = OSDynamicCast(OSNumber, getProperty("LayoutId"));
		if (layoutNum)
			mLayoutId = layoutNum->unsigned32BitValue();
		IOLog("VoodooHDA DBG: LayoutId plist -> mLayoutId=%u\n", (unsigned)mLayoutId);
	}
	IOLog("VoodooHDA DBG: final mLayoutId=%u\n", (unsigned)mLayoutId);
	if (mLayoutId)
		errorMsg("AppleALC: layout-id=%u\n", (unsigned int)mLayoutId);

//done:
	mPciNub->close(this);

	IOLog("VoodooHDA DBG: probe() returning result=%p\n", result);
	return result;
}

__attribute__((noinline, visibility("hidden")))
void VoodooHDADevice::disablePCIeNoSnoop(UInt16 vendorId)
{
	UInt16 snoop16;
	UInt8 snoop8;
	switch (vendorId) {
		case INTEL_VENDORID:
			/* Defines for Intel SCH HDA snoop control */
			snoop16 = mPciNub->configRead16( INTEL_SCH_HDA_DEVC );
			if (snoop16 & INTEL_SCH_HDA_DEVC_NOSNOOP) {
				mPciNub->configWrite16( INTEL_SCH_HDA_DEVC,	snoop16 & (~INTEL_SCH_HDA_DEVC_NOSNOOP));
			}
			break;
		case AMD_VENDORID:
			/* FALL THROUGH */
		case ATI_VENDORID:
			snoop8 = mPciNub->configRead8(0x42U);
			if (!(snoop8 & 2U)) {
				mPciNub->configWrite8(0x42U, (snoop8 & 0xf8U) | 2U);
			}
			break;
		case NVIDIA_VENDORID:
			snoop8 = mPciNub->configRead8(0x4eU);
			if ((snoop8 & 15U) != 15U) {
				mPciNub->configWrite8(0x4eU, (snoop8 & 0xf0U) | 15U);
			}
			break;
	}
}

bool VoodooHDADevice::initHardware(IOService *provider)
{
	bool result = false;
	UInt16 config, vendorId;
	UInt32 gCtl;
	UInt16 msiCtl;

	IOLog("VoodooHDA DBG: initHardware() called\n");

//moved here from init ----------
  mMsgBufferEnabled = false;
	mMsgBufferSize = MSG_BUFFER_SIZE;
	mMsgBufferPos = 0;
	
	mSwitchCh = false;
	mMsgBuffer = (char *) allocMem(mMsgBufferSize);
	if (!mMsgBuffer) {
		errorMsg("error: couldn't allocate message buffer (%ld bytes)\n", mMsgBufferSize);
		return false;
	}
	
	mExtMessageLock = IOLockAlloc();
	mExtMsgBufferSize = MSG_BUFFER_SIZE;
	mExtMsgBufferPos = 0;
	
	mExtMsgBuffer = (char *) allocMem(mExtMsgBufferSize);
	if (!mExtMsgBuffer) {
		errorMsg("error: couldn't allocate ext message buffer (%ld bytes)\n", mExtMsgBufferSize);
		return false;
	}
//--------------  
  
	//logMsg("VoodooHDADevice[%p]::initHardware\n", this);

	oldConfig = UINT16_MAX;
	if (!mPciNub || !super::initHardware(provider))
		goto done;
	if (!mPciNub->open(this)) {
		errorMsg("error: failed to open PCI device\n");
		goto done;
	}

	config = mPciNub->configRead16(kIOPCIConfigCommand);
	oldConfig = config;
	config |= (kIOPCICommandBusMaster | kIOPCICommandMemorySpace); // | kIOPCICommandMemWrInvalidate); //Slice
	 //config &= ~kIOPCICommandIOSpace; //Slice - not implemented for HDA
	mPciNub->configWrite16(kIOPCIConfigCommand, config);
	if (mPciNub->hasPCIPowerManagement(kPCIPMCD3Support))
		mPciNub->enablePCIPowerManagement(kPCIPMCSPowerStateD3);

	// Note: kIOMapInhibitCache is the default for PCI bars... - Zenith432
	mBarMap = mPciNub->mapDeviceMemoryWithIndex(0U);
	if (!mBarMap) {
		errorMsg("error: mapDeviceMemoryWith for BAR0 failed\n");
		goto done;
	}
	mRegBase = mBarMap->getVirtualAddress();
	if (!mRegBase) {
		errorMsg("error: getVirtualAddress for mBarMap failed\n");
		goto done;
	}
	char string[20];
//	strncpy(string, "Voodoo HDA Device", sizeof(string));
  snprintf(string, sizeof(string), "VoodooHDADevice%x ", (unsigned int)(mDeviceId >> 16));
	setDeviceName(string);
	setDeviceShortName("VoodooHDA ");
	setManufacturerName("Voodoo ");
	//TODO: setDeviceModelName
  snprintf(string, sizeof(string), "VoodooHDA:%x ", (unsigned int)(mDeviceId >> 16));
  setDeviceModelName(string);
	setDeviceTransportType(kIOAudioDeviceTransportTypeBuiltIn);

//	logMsg("deviceId: %08lx, subDeviceId: %08lx\n", mDeviceId, mSubDeviceId);

	vendorId = mDeviceId & 0xffff;
	if (vendorId == INTEL_VENDORID)
		mNotificationObj = installVoodooHDAMatchedNotificationHandlers();
	if (vendorId == INTEL_VENDORID) {
		/* TCSEL -> TC0 */
		UInt8 value = mPciNub->configRead8(0x44);
		mPciNub->configWrite8(0x44, value & 0xf8);
//		logMsg("TCSEL: %02x -> %02x\n", value, mPciNub->configRead8(0x44));
	}
	disablePCIeNoSnoop(vendorId);
	if (vendorId == NVIDIA_VENDORID &&
      !OSDynamicCast(OSBoolean, getProperty(kVoodooHDAAllowMSI))) {
		/*
		 * Disable MSI for NVIDIA controller if not in Info.plist.
		 *   Known to have problems with MSI (Quirk from HDAC)
		 */
		mAllowMSI = false;
	}
	msiCtl = mPciNub->configRead16(0x62);
	logMsg("MSI_CTL=0x%04x\n", msiCtl);

	/*
	 * Reset controller BEFORE reading capabilities.
	 * AMD Radeon GPUs report invalid CORB/RIRB size (0) unless
	 * the controller is reset first (FreeBSD commit dab9ef544868).
	 */
	if (!resetController(true)) {
		errorMsg("error: resetController failed\n");
		goto done;
	}

	if (!getCapabilities()) {
		errorMsg("error: getCapabilities failed\n");
		goto done;
	}

	mCorbMem = allocateDmaMemory(mCorbSize * sizeof (UInt32), "CORB", 0 /* kIOMapInhibitCache */);
	if (!mCorbMem) {
		errorMsg("error: allocateDmaMemory for CORB memory failed\n");
		goto done;
	}

	mRirbMem = allocateDmaMemory(mRirbSize * sizeof (RirbResponse), "RIRB", 0 /* kIOMapInhibitCache */);
	if (!mRirbMem) {
		errorMsg("error: allocateDmaMemory for RIRB memory failed\n");
		goto done;
	}

	initCorb();
	initRirb();

	setupWorkloop();
	enableEventSources();

	LOCK();

//	logMsg("Starting CORB Engine...\n");
	startCorb();
// logMsg("Starting RIRB Engine...\n");
	startRirb();

	logMsg("Enabling controller interrupt...\n");
	gCtl = readData32(HDAC_GCTL);
	logMsg("HDAC_CTL=0x%04x\n", gCtl);
	writeData32(HDAC_GCTL, gCtl | HDAC_GCTL_UNSOL);
	writeData32(HDAC_INTCTL, HDAC_INTCTL_CIE | HDAC_INTCTL_GIE);
	IODelay(1000);

	// todo: hdac_config_fetch(&mQuirksOn, &mQuirksOff);
	mQuirksOn = 0;
	mQuirksOff = 0;

	enableMsgBuffer(true);
//	logMsg("Scanning HDA codecs...\n");
	scanCodecs();
	/* Intel display codec: the timer polls for a display coming up (intelHdmiPollPresence) */
	for (int i = 0; i < HDAC_CODEC_MAX; i++)
		if (mCodecs[i] && mCodecs[i]->intelVendorNid && mTimerSource)
			mTimerSource->enable();
	enableMsgBuffer(false);
	UNLOCK();
	for (int n = 0; n < HDAC_CODEC_MAX; n++) {
		Codec *codec = mCodecs[n];
		if (!codec)
			continue;
		dumpMsg("Codec #%d: %s (vendor ID: %04x, device ID: %04x)\n", codec->cad, findCodecName(codec),
				codec->vendorId, codec->deviceId);
	}

	/* Create framebuffer notifier for ATI HDMI codecs */
	for (int n = 0; n < HDAC_CODEC_MAX; n++) {
		Codec *codec = mCodecs[n];
		if (!codec || !isAtiHdmiCodec(codec))
			continue;
		if (!mFBNotifier)
			mFBNotifier = VoodooHDAFramebufferNotifier::withDevice(this);
		if (mFBNotifier) {
			nid_t pins[VHDA_FB_MAX_PINS];
			int pinCount = 0;
			for (int fg = 0; fg < codec->numFuncGroups; fg++) {
				FunctionGroup *funcGroup = &codec->funcGroups[fg];
				if (funcGroup->nodeType != HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO)
					continue;
				for (int w = 0; w < funcGroup->numNodes; w++) {
					Widget *widget = &funcGroup->widgets[w];
					if (widget->enable && widget->type == HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX &&
						(HDA_PARAM_PIN_CAP_HDMI(widget->pin.cap) || HDA_PARAM_PIN_CAP_DP(widget->pin.cap)) &&
						pinCount < VHDA_FB_MAX_PINS)
						pins[pinCount++] = widget->nid;
				}
			}
			if (pinCount > 0) {
				mFBNotifier->registerATIPins(codec->cad, pins, pinCount);
				mFBNotifier->startMatching();
				IOLog("VoodooHDA HDMI: framebuffer notifier started for %d ATI pins\n", pinCount);
			}
		}
	}

	if (!mNumChannels) {
		errorMsg("error: no PCM channels found\n");
		goto done;
	}

	for (int n = 0; n < mNumChannels; n++) {
		if (!createAudioEngine(&mChannels[n])) {
			errorMsg("error: createAudioEngine for channel %d failed\n", n);
			goto done;
		}
	}
	if ((!audioEngines || (audioEngines->getCount() == 0)) && mNumHDMIEngines == 0) {
		errorMsg("error: no audio engines were created\n");
		goto done;
	}
	LOCK();
	//Slice - it's a time to switch engines
	for (int n = 0; n < HDAC_CODEC_MAX; n++) {
		Codec *codec = mCodecs[n];
		if (!codec) continue;
		for (int funcGroupNum = 0; funcGroupNum < codec->numFuncGroups; funcGroupNum++) {
			FunctionGroup *funcGroup = &codec->funcGroups[funcGroupNum];
			if (!funcGroup) continue;
			if (funcGroup->nodeType != HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO)
				continue;	
			if (funcGroup->mSwitchEnable)
				switchHandler(funcGroup, true);
		}
	}
	UNLOCK();

	if (mLateProbeMode && mTimerSource) {
		/* hdmi-audio: poll STATESTS every 2 s for 5 min for codecs that come up after start
		 * (the Intel display codec appears only once the display driver powers it) */
		mLateProbeTicks = 150;
		mLateTick = 0;
		mStarted = true;
		mTimerSource->setTimeoutMS(2000);
		mTimerSource->enable();
	}

	result = true;
done:
	if (!result)
		stop(provider);

	return result;
}

void VoodooHDADevice::stop(IOService *provider)
{
	logMsg("VoodooHDADevice[%p]::stop\n", this);

	if (mFBNotifier) {
		mFBNotifier->stopMatching();
		mFBNotifier->release();
		mFBNotifier = NULL;
	}
	if (mNotificationObj) {
		uninstallVoodooHDAMatchedNotificationHandlers(mNotificationObj);
		mNotificationObj = NULL;
	}

	pmSysctlUnregister();
	disableEventSources();

	if (mWorkLoop) {
		if (mPmTimer) {
			mPmTimer->cancelTimeout();
			mWorkLoop->removeEventSource(mPmTimer);
			mPmTimer->release();
			mPmTimer = NULL;
		}
		if (mTimerSource) {
			mWorkLoop->removeEventSource(mTimerSource);
			mTimerSource->release();
			mTimerSource = NULL;
		}

		if (mInterruptSource) {
			mWorkLoop->removeEventSource(mInterruptSource);
			mInterruptSource->release();
			mInterruptSource = NULL;
		}

		mWorkLoop->release();
		mWorkLoop = NULL;
	}

	if (mRegBase) {
		LOCK();
		if (!resetController(false))
			errorMsg("warning: resetController failed\n");
		UNLOCK();
	}
	if (mPciNub &&
		(mPciNub->isOpen(this) || mPciNub->open(this))) {
		if (oldConfig != UINT16_MAX)
			mPciNub->configWrite16(kIOPCIConfigCommand, oldConfig); //Slice
		mPciNub->enablePCIPowerManagement(kPCIPMCSPowerStateD0);
		mPciNub->close(this);
	}
	
	super::stop(provider);
}

#define FREE_LOCK(x)		do { if (x) { IOLockLock(x); IOLockFree(x); (x) = NULL; } } while (0)
#define FREE_DMA_MEMORY(x)	do { if (x) { freeDmaMemory(x); (x) = NULL; } } while (0)

void VoodooHDADevice::free()
{
//	IOLog("VoodooHDA DBG: free() called\n");
	logMsg("VoodooHDADevice[%p]::free\n", this);

	// if probe or initHardware (called by super start) fails, we end up here - stop is not called

	mMsgBufferEnabled = false;
	FREE(mMsgBuffer);
	FREE_LOCK(mMessageLock);
	
	FREE(mExtMsgBuffer);
	FREE_LOCK(mExtMessageLock);

	FREE(mPrefPanelMemoryBuf);
	FREE_LOCK(mPrefPanelMemoryBufLock);

	FREE_LOCK(mLock);

	if (mRegBase)
		mRegBase = 0;
	RELEASE(mBarMap);

	mPciNub = NULL;

	for (int i = 0; i < HDAC_CODEC_MAX; i++) {
		Codec *codec = mCodecs[i];
		if (!codec)
			continue;
		mCodecs[i] = NULL;
		if (codec->numFuncGroups)
			ASSERT(codec->funcGroups);
		else
			ASSERT(!codec->funcGroups);
		for (int j = 0; j < codec->numFuncGroups; j++) {
			FunctionGroup *funcGroup = &codec->funcGroups[j];
			FREE(funcGroup->widgets);
			if (funcGroup->nodeType == HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO) {
				FREE(funcGroup->audio.controls);
				FREE(funcGroup->audio.assocs);
				FREE(funcGroup->audio.pcmDevices);
			}
		}
		FREE(codec->funcGroups);
		FREE(codec);
	}

	FREE_DMA_MEMORY(mDmaPosMem);
	FREE_DMA_MEMORY(mCorbMem);
	FREE_DMA_MEMORY(mRirbMem);

	if (mNumChannels) {
		ASSERT(mChannels);
		for (int i = 0; i < mNumChannels; i++)
   			if (mChannels[i].numBlocks > 0)
   				FREE_DMA_MEMORY(mChannels[i].bdlMem);
		FREE(mChannels);
	} else
		ASSERT(!mChannels);

	super::free();
}

nid_t VoodooHDADevice::getHDMIPinForChannel(Channel *channel)
{
	if (!channel || !channel->funcGroup || channel->assocNum < 0)
		return (nid_t)-1;
	AudioAssoc *assoc = &channel->funcGroup->audio.assocs[channel->assocNum];
	for (int j = 0; j < 16; j++) {
		if (assoc->pins[j] <= 0) continue;
		Widget *w = widgetGet(channel->funcGroup, assoc->pins[j]);
		if (w && (HDA_PARAM_PIN_CAP_HDMI(w->pin.cap) || HDA_PARAM_PIN_CAP_DP(w->pin.cap)))
			return assoc->pins[j];
	}
	return (nid_t)-1;
}

bool VoodooHDADevice::createAudioEngine(Channel *channel)
{
	VoodooHDAEngine *audioEngine = NULL;
	bool result = false;
  auto codec = channel->funcGroup->codec;

	//logMsg("VoodooHDADevice[%p]::createAudioEngine\n", this);

	audioEngine = new VoodooHDAEngine;
  if (!audioEngine) return false;
	if (!audioEngine->initWithChannel(channel)) {
		errorMsg("error: VoodooHDAEngine::init failed\n");
  } else {

    LOCK();
    // cue8chalk: set volume change fix on the engine
    audioEngine->mEnableVolumeChangeFix = mEnableVolumeChangeFix;
    // VertexBZ: set Mute fix on the engine
    audioEngine->mEnableMuteFix = mEnableMuteFix;

    //  audioEngine->mDisableInputMonitor = mDisableInputMonitor;
    audioEngine->Boost = Boost;
    audioEngine->mSpkGainHalfDB = mSpkGainHalfDB;

    /*
     * For HDMI/DP engines, only activate if the pin has a connected display.
     * Inactive engines are stored for dynamic activation on hot-plug.
     */
    bool isHDMI = (channel->pcmDevice && channel->pcmDevice->digital >= 2);
    nid_t hdmiPin = isHDMI ? getHDMIPinForChannel(channel) : (nid_t)-1;
    
    if (mNumHDMIEngines < 0)
      mNumHDMIEngines = 0;

    if (isHDMI) {
      if (hdmiPin != (nid_t)-1 && mNumHDMIEngines < 16) {
        HDMIEngineSlot *slot = &mHDMIEngines[mNumHDMIEngines];
        slot->engine = audioEngine;
        slot->channel = channel;
        slot->pinNid = hdmiPin;
        slot->cad = codec->cad;
        slot->activated = false;
        slot->unsolTag = HDAC_UNSOLTAG_EVENT_HDMI; // Будет назначен позже при парсинге кодека
        slot->mirrorCandidate = false;
        slot->mirroredActive = false;
        
        /* RX5xx/Polaris HDMI safety: do not publish inactive/no-display
         * HDMI engines at boot.  Keep the slot retained for later hot-plug/ELD
         * activation, but only publish the IOAudioEngine when the pin reports
         * real presence (or AMD cached ELD presence).  This keeps CoreAudio
         * from creating "no display" HDMI outputs and avoids extra GPU/HDMI
         * churn during display init. */
        bool atiHDMI = isAtiHdmiCodec(codec);
        
        audioEngine->retain(); // Удерживаем ссылку для нашего массива
        
        // 🔧 СТРОГАЯ ПРОВЕРКА: и presence, и валидный ELD
        bool intelLate = mLateProbeMode && codec->intelVendorNid;	/* x3c */
        UInt32 pinSense = intelLate ? intelHdmiSensePin(codec->cad, hdmiPin) :
            sendCommand(HDA_CMD_GET_PIN_SENSE(codec->cad, hdmiPin), codec->cad);
        
        if (!atiHDMI && pinSense == HDAC_INVALID) pinSense = 0U;
        bool hasPresence = intelLate ? intelSinkPresent(pinSense) : (pinSense & (1U << 31)) != 0;
        bool eldValid = (pinSense & HDA_CMD_GET_PIN_SENSE_ELD_VALID) != 0;
                
        // Проверяем наличие ELD/EDID. В VoodooHDA данные монитора приходят как ELD.
        Widget *w = widgetGet(channel->funcGroup, hdmiPin);
        bool hasEdidEld = (w && w->eld && w->eld_len >= 20);
        
        logMsg("VoodooHDA DBG: HDMI pin=0x%x pinSense=0x%08x presence=%d eldValid=%d hasEdidEld=%d\n",
              hdmiPin, (unsigned)pinSense, hasPresence, eldValid, hasEdidEld);
        
        /* RX5xx/Polaris connected-only policy:
         * Do not publish ATI/AMD HDMI engines one-by-one while the parser is
         * still creating channels.  Many AMD HDMI codecs expose stale/cached
         * ELD on every pin, so early activation makes CoreAudio list five
         * identical HDMI outputs.  Store the slots now and let
         * updateHDMIEnginePresence() publish the safe effective set after all
         * channels exist. */
        if (!atiHDMI && hasPresence) {
          (void) setHDMIEngineDisplayName(NULL, slot, false);
          if (intelLate && w)
            intelHdmiNameEngine(slot, w);	/* x3c: monitor name from the ELD */
          IOReturn aret = activateAudioEngine(audioEngine);
          if (intelLate && mNumHDMIEngines < 16)
            mSlotActRet[mNumHDMIEngines] = aret;
          if (aret == kIOReturnSuccess) {
            slot->activated = true;
            result = true;
          }
        } else {
          result = true;
        }
        ++mNumHDMIEngines;
        UNLOCK();

        logMsg("VoodooHDA DBG: HDMI engine pin=%d presence=%d activated=%d%s\n",
                hdmiPin, hasPresence, slot->activated,
                slot->activated ? "" : " deferred-connected-only");
      } else {
        UNLOCK();
      }
    } else {
      UNLOCK();
      /* Non-HDMI: always activate */
      if (activateAudioEngine(audioEngine) != kIOReturnSuccess) {
        errorMsg("error: activateAudioEngine failed\n");
      } else {
        result = true;
      }
    }
  }

	RELEASE(audioEngine);

	return result;
}

IOReturn VoodooHDADevice::performPowerStateChange(IOAudioDevicePowerState oldPowerState,
		IOAudioDevicePowerState newPowerState, __unused UInt32 *microsecondsUntilComplete)
{
	IOReturn result = kIOReturnSuccess;

	//logMsg("VoodooHDADevice[%p]::performPowerStateChange(%d, %d)\n", this, oldPowerState, newPowerState);

	if (oldPowerState == kIOAudioDeviceSleep) {
		if (!resume()) {
			errorMsg("error: resume action failed\n");
			result = kIOReturnError;
		}
	} else if (newPowerState == kIOAudioDeviceSleep) {
		if (!suspend()) {
			errorMsg("error: suspend action failed\n");
			result = kIOReturnError;
		}
	}

	return result;
}

/*
 * Suspend and power down HDA bus and codecs.
 */
bool VoodooHDADevice::suspend()
{
		//logMsg("VoodooHDADevice[%p]::suspend\n", this);

	LOCK();
	mPmSusp = true;	/* vhda-pm */
	if (mPmTimer)
		mPmTimer->cancelTimeout();
	if (mSleepFix) {
		/* kext-audit x3k-a1: the 10 s poll timer runs on our own workloop and kept sending ~250 codec verbs per
		 * tick to the reset controller during sleep (each verb then busy-waits up to 20 ms in sendCommands) */
		mHwSuspended = true;
		if (mTimerSource)
			mTimerSource->cancelTimeout();
	}
		//Slice - trace PCI
/*	for (int i=0; i<0xff; i+=16) {
		for(int j=0; j<15; j+=4)
			logMsg("(%02x)=%08x   ",(unsigned int)(i+j), (unsigned int)mPciNub->configRead32(i+j));  //for trace
		logMsg("\n");
	}*/
		//	
	for (int i = 0; i < mNumChannels; i++) {
		if (mChannels[i].flags & HDAC_CHN_RUNNING) {
			errorMsg("warning: found active channel during suspend action\n");
			channelStop(&mChannels[i], false);
		}
		mChannels[i].flags |= HDAC_CHN_SUSPEND;
	}

	for (int codecNum = 0; codecNum < HDAC_CODEC_MAX; codecNum++) {
		Codec *codec = mCodecs[codecNum];
		if (!codec)
			continue;
		for (int funcGroupNum = 0; funcGroupNum < codec->numFuncGroups; funcGroupNum++) {
			FunctionGroup *funcGroup = &codec->funcGroups[funcGroupNum];
	//		logMsg("Power down FG cad=%d nid=%d to the D3 state...\n", codec->cad, funcGroup->nid);
			sendCommand(HDA_CMD_SET_POWER_STATE(codec->cad, funcGroup->nid, HDA_CMD_POWER_STATE_D3),
					codec->cad);
		}
	}

//	logMsg("Resetting controller...\n");
	if (!resetController(false)) {
		errorMsg("error: resetController failed\n");
		if (mSleepFix)
			UNLOCK();	/* kext-audit: stock returned with mLock held */
		return false;
	}

	UNLOCK();

//	logMsg("Suspend done.\n");

	return true;
}

/*
 * Powerup and restore HDA bus and codecs state.
 */
/*
 * d5: power up and restore one codec after a link reset (the body of the stock resume() codec loop).  mLock held;
 * dropped around mixerResume() as before.
 */
void VoodooHDADevice::restoreCodecLocked(Codec *codec)
{
	for (int funcGroupNum = 0; funcGroupNum < codec->numFuncGroups; funcGroupNum++) {
		FunctionGroup *funcGroup = &codec->funcGroups[funcGroupNum];
		if (funcGroup->nodeType != HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO) {
			logMsg("Power down unsupported non-audio FG cad=%d nid=%d to the D3 state...\n",
					codec->cad, funcGroup->nid);
			sendCommand(HDA_CMD_SET_POWER_STATE(codec->cad, funcGroup->nid, HDA_CMD_POWER_STATE_D3),
					codec->cad);
			continue;
		}

//			logMsg("Power up audio FG cad=%d nid=%d...\n", funcGroup->codec->cad, funcGroup->nid);
		powerup(funcGroup);
		applyAppleALCWakeVerbs(funcGroup);
//			logMsg("AFG commit...\n");
		audioCommit(funcGroup);
//			logMsg("HP switch init...\n");
		UNLOCK(); // xxx
		for (int i = 0; i < funcGroup->audio.numPcmDevices; i++) {
//				logMsg("OSS mixer reinitialization...\n");
			mixerResume(&funcGroup->audio.pcmDevices[i]);
		}

		LOCK(); // xxx

		switchInit(funcGroup);

		if (funcGroup->mSwitchEnable)
			switchHandler(funcGroup, false);

	}
}

/*
 * d5: poll timer (mLock held): restore display codecs whose resume() restore was deferred, once XeGfx has powered
 * display audio and the codec has announced itself in STATESTS.  One register read per tick while pending.
 */
void VoodooHDADevice::restorePendingCodecsLocked()
{
	UInt16 st = 0;
	bool read = false;
	for (int n = 0; n < HDAC_CODEC_MAX; n++) {
		Codec *codec = mCodecs[n];
		if (!codec || !codec->restorePending)
			continue;
		if (!read) {
			st = readData16(HDAC_STATESTS);
			read = true;
		}
		if (!HDAC_STATESTS_SDIWAKE(st, n)) {
			/* not announced: one quiet vendor-id read (single 2 ms wait), in case the wake pulse came before
			 * the bit could latch; the codec answers only once display audio is powered */
			codec->restorePending = false;
			mSendQuiet = true;
			mSendRetries = 1;
			UInt32 id = sendCommand(HDA_CMD_GET_PARAMETER(n, 0, HDA_PARAM_VENDOR_ID), n);
			mSendQuiet = false;
			mSendRetries = 0;
			if (id == HDAC_INVALID || (id >> 16) != codec->vendorId) {
				codec->restorePending = true;
				continue;
			}
		}
		writeData16(HDAC_STATESTS, (UInt16)(1U << n));
		codec->restorePending = false;
		logMsg("VoodooHDA HDMI: codec #%d powered (STATESTS 0x%04x), restoring\n", n, (unsigned)st);
		restoreCodecLocked(codec);
	}
}

bool VoodooHDADevice::resume()
{
	logMsg("VoodooHDADevice[%p]::resume\n", this);

	LOCK();
		//Slice - dump PCI to understand what is the sleep issue
/*	for (int i=0; i<0xff; i+=16) {
		for(int j=0; j<15; j+=4)
			logMsg("(%02x)=%08x   ",(unsigned int)(i+j), (unsigned int)mPciNub->configRead32(i+j));  //for trace
		logMsg("\n");
	}*/
		//Slice - this trick was resolved weird sleep issue
	int vendorId = mDeviceId & 0xffff;
	if (vendorId == INTEL_VENDORID) {
		/* TCSEL -> TC0 */
		UInt8 value = mPciNub->configRead8(0x44);
		mPciNub->configWrite8(0x44, value & 0xf8);
			//		logMsg("TCSEL: %02x -> %02x\n", value, mPciNub->configRead8(0x44));
	}
	disablePCIeNoSnoop(static_cast<UInt16>(vendorId));

	logMsg("Resetting controller...\n");
	if (!resetController(true)) {
		errorMsg("error: resetController failed\n");
		if (mLateProbeMode)
			UNLOCK();	/* hdmi-audio x3: do not return with mLock held (stock leaks it here) */
		return false;
	}

	initCorb();
	initRirb();
//Slice

//	setupWorkloop();
//	enableEventSources();

//	logMsg("Starting CORB Engine...\n");
	startCorb();
//	logMsg("Starting RIRB Engine...\n");
	startRirb();

//	logMsg("Enabling controller interrupt...\n");
	writeData32(HDAC_GCTL, readData32(HDAC_GCTL) | HDAC_GCTL_UNSOL);
	writeData32(HDAC_INTCTL, HDAC_INTCTL_CIE | HDAC_INTCTL_GIE);
	IODelay(1000);

	UInt16 resumeStateStatus = mLateProbeMode ? readData16(HDAC_STATESTS) : 0;
	for (int codecNum = 0; codecNum < HDAC_CODEC_MAX; codecNum++) {
		Codec *codec = mCodecs[codecNum];
		if (!codec)
			continue;
		codec->restorePending = false;
		if (codec->lateProbed && !HDAC_STATESTS_SDIWAKE(resumeStateStatus, codecNum)) {
			/* d5: the display codec is powered by the display engine; XeGfx powers display audio and pulses the
			 * codec wake only in its own resume, ~0.8 s (full wake) to ~3.9 s (dark wake) after this point.  Leave
			 * the codec alone (sendCommands() answers its verbs HDAC_INVALID without touching the link) and restore
			 * it from the poll timer when its STATESTS bit appears. */
			codec->restorePending = true;
			logMsg("VoodooHDA HDMI: codec #%d not powered yet (STATESTS 0x%04x), restore deferred\n",
					codecNum, (unsigned)resumeStateStatus);
			continue;
		}
		if (codec->lateProbed)
			writeData16(HDAC_STATESTS, (UInt16)(1U << codecNum));
		restoreCodecLocked(codec);
	}

	for (int i = 0; i < mNumChannels; i++) {
		if (!(mChannels[i].flags & HDAC_CHN_SUSPEND)) {
			errorMsg("warning: found non-suspended channel during resume action\n");
			continue;
		}
		mChannels[i].flags &= ~HDAC_CHN_SUSPEND;
	}

	mRelinkAt = 0;	/* a wake was a link reset already; relinkForLateCodec() sets its own next point */
	mRtkHpDone = false;	/* x3i: redo the ALC236 headphone init after the codec reset */
	if (mMicLedMode)
		mMicLedDirty = true;	/* micmute-led x3m: the codec reset cleared the LED; the poll timer re-applies it */
	if (mLateProbeMode && !intelCodecProbed() && mLateProbeTicks < 30) {
		/* hdmi-audio x3: a wake (or a relink) is a full link reset with the display audio powered, which is when
		 * the Intel display codec announces itself on Linux; look for it again for 60 s */
		mLateProbeTicks = 30;
		mLateTick = 0;
		IOLog("VoodooHDA HDMI: resume: STATESTS 0x%04x, late probe re-armed for 60 s\n",
				(unsigned)readData16(HDAC_STATESTS));
	}
	mPmIdle = false;	/* vhda-pm: resume() powered every node up and restored the state */
	mPmNodesDown = mPmWakeReq = false;
	mPmSusp = false;
	mPmLastNs = mach_absolute_time();
	if (gPmEnable > 0)
		pmArm(gPmIdleMs);
	if (mSleepFix && mHwSuspended) {
		mHwSuspended = false;
		mPollTick = 0;	/* publish the diag state on the first tick after wake */
		if (mTimerSource && mTimerSource->isEnabled())
			armPollTimer(2000);
	}

	UNLOCK();

//	logMsg("Resume done.\n");

	return true;
}

/******************************************************************************************/
/******************************************************************************************/

/*
 * Reset the controller to a quiescent and known state.
 hdac_reset(struct hdac_softc *sc, int wakeup)
 */
bool VoodooHDADevice::resetController(bool wakeup)
{
	UInt32 gctl;

	//logMsg("VoodooHDADevice[%p]::resetController(%d)\n", this, wakeup);

	/* Make sure WAKEEN bits are off */
	writeData16(HDAC_WAKEEN, 0U);

	/* Stop all Streams DMA engine */
	for (int i = 0; i < mInStreamsSup; i++)
		writeData32(HDAC_ISDCTL(i), 0);
	for (int i = 0; i < mOutStreamsSup; i++)
		writeData32(HDAC_OSDCTL(i), 0);
	for (int i = 0; i < mBiStreamsSup; i++)
		writeData32(HDAC_BSDCTL(i), 0);

	/* Stop Control DMA engines. */
	writeData8(HDAC_CORBCTL, 0);
	writeData8(HDAC_RIRBCTL, 0);

	/* Reset DMA position buffer. */
	writeData32(HDAC_DPIBLBASE, 0);
	writeData32(HDAC_DPIBUBASE, 0);

	/* d5: STATESTS is not cleared by CRST (HDA 1.0a 3.3.9), so a bit raised before suspend survived the link reset
	 * and resume() took the unpowered display codec for present (65 verb TIMEOUTs, ~2 s, on every dark wake).
	 * Clear it while the link is still out of reset, as Linux snd_hdac_bus_reset_link() does; after the reset
	 * every set bit is a codec that announced itself on this link-up. */
	if (readData32(HDAC_GCTL) & HDAC_GCTL_CRST)
		writeData16(HDAC_STATESTS, HDAC_STATESTS_SDIWAKE_MASK);

	/* Reset the controller. The reset must remain asserted for a minimum of 100us. */
	gctl = readData32(HDAC_GCTL);
	writeData32(HDAC_GCTL, gctl & ~HDAC_GCTL_CRST);
	for (int count = 0; count < 10000; count++) {
		gctl = readData32(HDAC_GCTL);
		if (!(gctl & HDAC_GCTL_CRST))
			break;
		IODelay(10);
	}
	if (gctl & HDAC_GCTL_CRST) {
		errorMsg("error: unable to put controller in reset\n");
		return false;
	}

	/* If wakeup is not requested - leave the controller in reset state. */
	if (!wakeup)
		return true;

	IODelay(100);
	gctl = readData32(HDAC_GCTL);
	writeData32(HDAC_GCTL, gctl | HDAC_GCTL_CRST);
	for (int count = 0; count < 10000; count++) {
		gctl = readData32(HDAC_GCTL);
		if (gctl & HDAC_GCTL_CRST)
			break;
		IODelay(10);
	}
	if (!(gctl & HDAC_GCTL_CRST)) {
		errorMsg("error: controller stuck in reset\n");
		return false;
	}

	/* Wait for codecs to finish their own reset sequence. The delay here
	 * should be of 250us but for some reasons, on it's not enough on my
	 * computer. Let's use twice as much as necessary to make sure that
	 * it's reset properly. */
	IODelay(1000);

	return true;
}

/*
 * Retreive the general capabilities of the hdac;
 *	Number of Input Streams
 *	Number of Output Streams
 *	Number of bidirectional Streams
 *	64bit ready
 *	CORB and RIRB sizes
 */
bool VoodooHDADevice::getCapabilities()
{
	bool result = false;
	UInt16 globalCap;
	UInt8 corbSizeReg, rirbSizeReg;

//	logMsg("VoodooHDADevice[%p]::getCapabilities\n", this);

	globalCap = readData16(HDAC_GCAP);
	mInStreamsSup = HDAC_GCAP_ISS(globalCap);
	mOutStreamsSup = HDAC_GCAP_OSS(globalCap);
	mBiStreamsSup = HDAC_GCAP_BSS(globalCap);
	mSDO = HDAC_GCAP_NSDO(globalCap);
	IOLog("VoodooHDA DBG: GCAP=0x%04x ISS=%d OSS=%d BSS=%d NSDO=%d 64bit=%d\n",
		  globalCap, mInStreamsSup, mOutStreamsSup, mBiStreamsSup, mSDO,
		  (int)HDA_FLAG_MATCH(globalCap, HDAC_GCAP_64OK));

	mSupports64Bit = HDA_FLAG_MATCH(globalCap, HDAC_GCAP_64OK);
	if ((mDeviceId & ~0x30000U) == HDA_NVIDIA_MCP78_1)	// Quirk from HDAC
		mSupports64Bit = false;

	corbSizeReg = readData8(HDAC_CORBSIZE);
	if ((corbSizeReg & HDAC_CORBSIZE_CORBSZCAP_256) == HDAC_CORBSIZE_CORBSZCAP_256)
		mCorbSize = 256;
	else if ((corbSizeReg & HDAC_CORBSIZE_CORBSZCAP_16) == HDAC_CORBSIZE_CORBSZCAP_16)
		mCorbSize = 16;
	else if ((corbSizeReg & HDAC_CORBSIZE_CORBSZCAP_2) == HDAC_CORBSIZE_CORBSZCAP_2)
		mCorbSize = 2;
	else {
		/* Hardware reports invalid CORB size (e.g. AMD Radeon GPUs).
		 * Default to 256 and write back to register (FreeBSD PR 289284). */
		errorMsg("warning: invalid CORB size (%02x), defaulting to 256\n", corbSizeReg);
		mCorbSize = 256;
		writeData8(HDAC_CORBSIZE, HDAC_CORBSIZE_CORBSIZE(HDAC_CORBSIZE_CORBSIZE_256));
	}

	rirbSizeReg = readData8(HDAC_RIRBSIZE);
	if ((rirbSizeReg & HDAC_RIRBSIZE_RIRBSZCAP_256) == HDAC_RIRBSIZE_RIRBSZCAP_256)
		mRirbSize = 256;
	else if ((rirbSizeReg & HDAC_RIRBSIZE_RIRBSZCAP_16) == HDAC_RIRBSIZE_RIRBSZCAP_16)
		mRirbSize = 16;
	else if ((rirbSizeReg & HDAC_RIRBSIZE_RIRBSZCAP_2) == HDAC_RIRBSIZE_RIRBSZCAP_2)
		mRirbSize = 2;
	else {
		/* Hardware reports invalid RIRB size (e.g. AMD Radeon GPUs).
		 * Default to 256 and write back to register (FreeBSD PR 289284). */
		errorMsg("warning: invalid RIRB size (%02x), defaulting to 256\n", rirbSizeReg);
		mRirbSize = 256;
		writeData8(HDAC_RIRBSIZE, HDAC_RIRBSIZE_RIRBSIZE(HDAC_RIRBSIZE_RIRBSIZE_256));
	}

//	logMsg("    CORB size: %d\n", mCorbSize);
//	logMsg("    RIRB size: %d\n", mRirbSize);
//	logMsg("      Streams: ISS=%d OSS=%d BSS=%d\n", mInStreamsSup, mOutStreamsSup, mBiStreamsSup);

	ASSERT(mCorbSize);
	ASSERT(mRirbSize);

	result = true;
	return result;
}

/******************************************************************************************/
/******************************************************************************************/

UInt8 VoodooHDADevice::readData8(UInt32 offset)
{
	return *(volatile UInt8 *) ((UInt8 *) mRegBase + offset);
}

UInt16 VoodooHDADevice::readData16(UInt32 offset)
{
	return *(volatile UInt16 *) ((UInt8 *) mRegBase + offset);
}

UInt32 VoodooHDADevice::readData32(UInt32 offset)
{
	return *(volatile UInt32 *) ((UInt8 *) mRegBase + offset);
}

void VoodooHDADevice::writeData8(UInt32 offset, UInt8 value)
{
	*(volatile UInt8 *) ((UInt8 *) mRegBase + offset) = value;
}

void VoodooHDADevice::writeData16(UInt32 offset, UInt16 value)
{
	*(volatile UInt16 *) ((UInt8 *) mRegBase + offset) = value;
}

void VoodooHDADevice::writeData32(UInt32 offset, UInt32 value)
{
	*(volatile UInt32 *) ((UInt8 *) mRegBase + offset) = value;
}

/******************************************************************************************/
/******************************************************************************************/

void VoodooHDADevice::lockMsgBuffer()
{
	ASSERT(mMessageLock);
	IOLockLock(mMessageLock);
}

void VoodooHDADevice::unlockMsgBuffer()
{
	ASSERT(mMessageLock);
	IOLockUnlock(mMessageLock);
}

void VoodooHDADevice::enableMsgBuffer(bool isEnabled)
{
	if (mMsgBufferEnabled == isEnabled) {
		errorMsg("warning: enableMsgBuffer(%d) has no effect\n", isEnabled);
		return;
	}

	lockMsgBuffer();
	mMsgBufferEnabled = isEnabled;
	if (isEnabled) {
		bzero(mMsgBuffer, mMsgBufferSize);
		mMsgBufferPos = 0;
	}
	unlockMsgBuffer();
}

void VoodooHDADevice::logMsg(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	messageHandler(kVoodooHDAMessageTypeGeneral, format, args);
	va_end(args);
}

void VoodooHDADevice::errorMsg(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	messageHandler(kVoodooHDAMessageTypeError, format, args);
	va_end(args);
}

void VoodooHDADevice::dumpMsg(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	messageHandler(kVoodooHDAMessageTypeDump, format, args);
	va_end(args);
}

void VoodooHDADevice::messageHandler(UInt32 type, const char *format, va_list args)
{
	bool lockExists;
	int length;

	ASSERT(type);
	ASSERT(format);
	ASSERT(args);

	lockExists = (!isInactive() && mMessageLock);
	if (lockExists)
		lockMsgBuffer(); // utilize message buffer lock for console logging as well

	switch (type) {

	case kVoodooHDAMessageTypeGeneral:
		if (mVerbose < 1)
			break;
	case kVoodooHDAMessageTypeError:
		vprintf(format, args);
		break;
	case kVoodooHDAMessageTypeDump:
		if (mVerbose >= 2) {
			va_list args2;
			va_copy(args2, args);
			vprintf(format, args2);
			va_end(args2);
		}
		if (lockExists && mMsgBufferEnabled) {
			//ASSERT(mMsgBufferPos < (mMsgBufferSize - 1));
			if(mMsgBufferPos > (mMsgBufferSize - 255)) break;
			if (mMsgBufferPos != (mMsgBufferSize - 256)) {
				length = vsnprintf(mMsgBuffer + mMsgBufferPos, mMsgBufferSize - mMsgBufferPos,
						format, args);
				if (length > 0 && length < 255)
					mMsgBufferPos += length;
				else if (length < 0)
					IOLog("warning: vsnprintf in dumpMsg failed\n");
			}
		}
		break;
	default:
		BUG("unknown message type");
	}

	if (lockExists)
		unlockMsgBuffer();
}

IOReturn VoodooHDADevice::runAction(UInt32 *action, UInt32 *outSize, void **outData, void *extraArg)
{
	//logMsg("VoodooHDADevice[%p]::runAction(0x%lx, %p, %p, %p)\n", this, *action, outSize, outData, extraArg);

	ASSERT(outSize);
	ASSERT(outData);

	ASSERT(commandGate);
	ASSERT(mActionHandler);

	return commandGate->runAction(mActionHandler, action, (UInt32 *) outSize, (void *) outData,
			extraArg);
}

__attribute__((visibility("hidden")))
IOReturn VoodooHDADevice::handleAction(OSObject *owner, void *arg0, void *arg1, void *arg2,
		__unused void *arg3)
{
	VoodooHDADevice *device;
	IOReturn result = kIOReturnSuccess;
	UInt32 action = *static_cast<UInt32 const*>(arg0);

	UInt32 *outSize = (UInt32 *) arg1;
	void **outData = (void **) arg2;

	device = OSDynamicCast(VoodooHDADevice, owner);
	if (!device)
		return kIOReturnBadArgument;

	//device->logMsg("VoodooHDADevice[%p]::handleAction(0x%lx, %p, %p)\n", owner, action, outSize, outData);

	if ((action & 0xffff0000U) == kVoodooHDAActionMicLed) {	/* micmute-led x3m */
		UInt8 mode = (action >> 8) & 0xff, st = action & 0xff;
		*outSize = 0;
		*outData = NULL;
		if (!device->mMicLedAllowed)
			return kIOReturnNotPermitted;
		if (mode > 5 || (st > 2))
			return kIOReturnBadArgument;
		device->lock(__FUNCTION__);
		bool asleep = (device->mSleepFix && device->mHwSuspended) || device->mPmIdle;
		if (device->mPmIdle && !device->mPmSusp && st == 1) {	/* vhda-pm: wake applies the LED (dirty) */
			device->mPmWakeReq = true;
			device->pmArm(1);
		} else if (gPmEnable > 0)
			device->pmArm(gPmIdleMs);
		if (st != 2) {
			if (device->mMicLedMode && device->mMicLedMode != mode && !asleep)
				device->micLedRestore(device->mMicLedMode);
			device->mMicLedMode = mode;
			device->mMicLedState = st;
			device->mMicLedDirty = mode && (asleep || !device->micLedWrite(mode, st));
			device->mMicLedSets++;
		}
		if (!asleep)
			device->micLedReadback();
		device->unlock(__FUNCTION__);
		char buf[128];
		snprintf(buf, sizeof buf, "mode %u state %u gpio %06x pin1a %02x coef35 %04x sets %d dirty %d",
				(unsigned)device->mMicLedReply[0], (unsigned)device->mMicLedReply[1], (unsigned)device->mMicLedReply[2],
				(unsigned)device->mMicLedReply[3], (unsigned)device->mMicLedReply[4], device->mMicLedSets,
				(int)device->mMicLedDirty);
		device->setProperty("VoodooHDA-MicLED", buf);
		*outSize = sizeof(device->mMicLedReply);
		*outData = device->mMicLedReply;
		return kIOReturnSuccess;
	}

	if((action & 0xFF)  == kVoodooHDAActionSetMixer) {
		 //Команда от PrefPanel
		UInt8 value;  // slide value
		UInt8 sliderNum;  //OSS device
		UInt8 tabNum; //Channel number

		tabNum = ((action >> 8) & 0xFF);
		sliderNum = ((action >> 16) & 0xFF);
		value = ((action >> 24) & 0xFF);

		device->changeSliderValue(tabNum, sliderNum, value);

		*outSize = 0;
		*outData = NULL;

		return result;
	}

	if((action & 0x60)  == kVoodooHDAActionSetMath) {
		UInt8 ch, opt, val;
		ch = ((action >> 8) & 0xFF);
		opt = ((action >> 16) & 0xFF);
		val = ((action >> 24) & 0xFF);
		//IOLog("HDA: Channel=%02x Options=%02x Value=%02x\n", ch, opt, val);
			  //device->vectorize?"Yes":"No", device->noiseLevel,
			  //device->useStereo?"Yes":"No", device->StereoBase);


		if (ch < device->nSliderTabsCount) {
			device->lockPrefPanelMemoryBuf();
			device->mPrefPanelMemoryBuf[ch].vectorize = ((opt & 0x1) == 1);
			device->mPrefPanelMemoryBuf[ch].noiseLevel = (val & 0x0F);
			device->mPrefPanelMemoryBuf[ch].useStereo = ((opt & 0x2) == 2);
			device->mPrefPanelMemoryBuf[ch].StereoBase = (val & 0xF0) >> 4;
			device->unlockPrefPanelMemoryBuf();
		}

		device->setMath(ch, opt, val);
/*
		device->vectorize = ((opt & 0x1) == 1);
		device->noiseLevel = (val & 0x0F);
		device->useStereo = ((opt & 0x2) == 2);
		device->StereoBase = (val & 0xF0) >> 4;
*/
		*outSize = 0;
		*outData = NULL;

		return result;		
		}

	//Команда от моей версии getDump для обновления данных об усилении
	if((action & 0xFF)  == kVoodooHDAActionGetMixers) {

//		device->LOCK();
		device->updateExtDump();
//		device->UNLOCK();

		*outSize = 0;
		*outData = NULL;

		return result;
	}


	switch (action) {
	case kVoodooHDAActionTest:
		device->logMsg("test action received\n");
		*outSize = 0;
		*outData = NULL;
		break;
	default:
		result = kIOReturnBadArgument;
		*outSize = 0;
		*outData = NULL;
	}

	return result;
}
// from v0.2.2
/******************************************************************************************/
ChannelInfo *VoodooHDADevice::getChannelInfo() {
	int ossDev=1, i=0;
	ChannelInfo *info = (ChannelInfo*)allocMem(sizeof(ChannelInfo) * mNumChannels);
	VoodooHDAEngine *engine;
	const char *pName;
	
	for(; i < mNumChannels; i++) {
		engine = lookupEngine(i);
		if (!engine)
			continue;
		pName = engine->getPortName();
		snprintf(info[i].name, strlen(pName)+1, "%s", pName);
		info[i].numChannels = mNumChannels;

		// initialise
		// We dont want to control Master Volume in our PrefPane -> we start at ossDev=1
		for(ossDev = 1 ; ossDev < SOUND_MIXER_NRDEVICES ; ossDev++) {
			const char *name;
			UInt32 ossMask;
			//name = engine->getOssDevName(ossDev);
			name = engine->mPortName;
			
			if (engine->getEngineDirection() == kIOAudioStreamDirectionOutput)
				ossMask = engine->mChannel->pcmDevice->devMask;
			else
				ossMask = engine->mChannel->pcmDevice->recDevMask;
			
			info[i].mixerValues[ossDev-1].enabled = false;			
			if ((ossMask & (1 << ossDev)) == 0)
				continue;
			
			info[i].mixerValues[ossDev-1].mixId = ossDev;
			info[i].mixerValues[ossDev-1].enabled = true;
			info[i].mixerValues[ossDev-1].value = engine->mChannel->pcmDevice->left[ossDev];// mMixerDefaults[ossDev];
			snprintf(info[i].mixerValues[ossDev-1].name, strlen(name)+1, "%s", name);
		}
		info[i].mixerValues[24].mixId = 0;
		info[i].mixerValues[24].enabled = true;
		info[i].mixerValues[24].value = engine->mChannel->pcmDevice->left[0];// mMixerDefaults[ossDev];
		info[i].vectorize = engine->mChannel->vectorize;
		info[i].noiseLevel = engine->mChannel->noiseLevel;
		info[i].useStereo = engine->mChannel->useStereo;
		info[i].StereoBase = engine->mChannel->StereoBase;
	}
	
	return info;
}

/******************************************************************************************/
/******************************************************************************************/

bool VoodooHDADevice::setupWorkloop()
{
	//logMsg("VoodooHDADevice[%p]::setupWorkloop\n", this);

	mWorkLoop = IOWorkLoop::workLoop(); // create our own workloop (super has workLoop member)

	mTimerSource = IOTimerEventSource::timerEventSource(this,
			(IOTimerEventSource::Action) &VoodooHDADevice::timeoutOccurred);
	if (!mTimerSource) {
		errorMsg("error: couldn't allocate timer event source\n");
		return false;
	}
	mTimerSource->disable();
	if (mWorkLoop->addEventSource(mTimerSource) != kIOReturnSuccess) {
		errorMsg("error: couldn't add timer event source to workloop\n");
		return false;
	}
	mTimerSource->setTimeoutMS(5000);

	/* vhda-pm 3.7.5d2: idle power timer; does nothing until debug.vhda_pm.enable = 1 */
	mPmTimer = IOTimerEventSource::timerEventSource(this, (IOTimerEventSource::Action) &VoodooHDADevice::pmTimeout);
	if (mPmTimer && mWorkLoop->addEventSource(mPmTimer) == kIOReturnSuccess) {
		mPmTimer->enable();
		pmSysctlRegister();
	} else if (mPmTimer) {
		mPmTimer->release();
		mPmTimer = NULL;
	}

	IOService* _provider = getProvider();
	mInterruptSource = IOFilterInterruptEventSource::filterInterruptEventSource(this,
			(IOInterruptEventAction) &VoodooHDADevice::interruptHandler,
			(IOFilterInterruptEventSource::Filter) &VoodooHDADevice::interruptFilter,
			_provider, findInterruptIndex(_provider, mAllowMSI));
	if (!mInterruptSource) {
		errorMsg("error: couldn't allocate interrupt event source\n");
		return false;
	}
	mInterruptSource->disable();
	if (mWorkLoop->addEventSource(mInterruptSource) != kIOReturnSuccess) {
		errorMsg("error: couldn't add interrupt event source to workloop\n");
		return false;
	}

	return true;
}

__attribute__((noinline, visibility("hidden")))
int VoodooHDADevice::findInterruptIndex(IOService* target, bool allowMSI)
{
	int source, interruptType, pinInterruptToUse, msgInterruptToUse;
	bool isMsgInterruptFound;

	isMsgInterruptFound = false;
	pinInterruptToUse = 0;
	msgInterruptToUse = 0;
	for (interruptType = 0, source = 0;
		 target->getInterruptType(source, &interruptType) == kIOReturnSuccess;
		 ++source)
		if (interruptType & kIOInterruptTypePCIMessaged) {
			if (!isMsgInterruptFound) {
				isMsgInterruptFound = true;
				msgInterruptToUse = source;
			}
		} else
			pinInterruptToUse = source;
	return (isMsgInterruptFound && allowMSI) ? msgInterruptToUse : pinInterruptToUse;
}

void VoodooHDADevice::enableEventSources()
{
	//logMsg("VoodooHDADevice[%p]::enableEventSources\n", this);

	if (mInterruptSource)
		mInterruptSource->enable();
	if (mTimerSource && (mVerbose >= 3))
		mTimerSource->enable();
}

void VoodooHDADevice::disableEventSources()
{
	//logMsg("VoodooHDADevice[%p]::disableEventSources\n", this);

	if (mTimerSource)
		mTimerSource->disable();
	if (mInterruptSource)
		mInterruptSource->disable();
}

__attribute__((visibility("hidden")))
bool VoodooHDADevice::interruptFilter(OSObject *owner, __unused IOFilterInterruptEventSource *source)
{
	VoodooHDADevice *device;
	UInt32 status;

#if 0
	device = OSDynamicCast(VoodooHDADevice, owner);
#else
	/*
	 * Not sure OSDynamicCast is safe in interrupt context, and
	 *   anyhow, this function will never get called with any
	 *   other OSObject. - Zenith432
	 */
	device = static_cast<VoodooHDADevice*>(owner);
#endif
	if (!device)
		return false;

	status = *(UInt32 volatile*) ((UInt8 *) device->mRegBase + HDAC_INTSTS);
	if (!HDA_FLAG_MATCH(status, HDAC_INTSTS_GIS))
		return false;
	/*
	 * Note: If multiple stream primary interrupts take place
	 *   before threaded handler, last time-stamp is used.
	 */
	if (status & HDAC_INTSTS_SIS_MASK)
		device->mIntrTimeStamp = mach_absolute_time();
	*(UInt32 volatile*) ((UInt8 *) device->mRegBase + HDAC_INTSTS) = status;
	OSBitOrAtomic(status, &device->mIntStatus);

	return true;
}

__attribute__((visibility("hidden")))
void VoodooHDADevice::interruptHandler(OSObject *owner, __unused IOInterruptEventSource *source,
		__unused int count)
{
#if 0
	VoodooHDADevice *device = OSDynamicCast(VoodooHDADevice, owner);
#else
	/*
	 * Not interrupt context anymore, but OSDynamicCast
	 *   still not needed - Zenith432.
	 */
	VoodooHDADevice *device = static_cast<VoodooHDADevice*>(owner);
#endif
	if (!device)
		return;
	device->handleInterrupt();
}

VoodooHDAEngine *VoodooHDADevice::lookupEngine(int channelId)
{
	OSCollectionIterator *engineIter;
	VoodooHDAEngine *engine = NULL;

	engineIter = OSCollectionIterator::withCollection(audioEngines);
	engineIter->reset();
	while ((engine = OSDynamicCast(VoodooHDAEngine, engineIter->getNextObject()))) {
//		ASSERT(OSDynamicCast(VoodooHDAEngine, engine));
		if (engine->getEngineId() == channelId)
			break;
	}
	RELEASE(engineIter);

	return engine;
}

void VoodooHDADevice::handleChannelInterrupt(int channelId)
{
	VoodooHDAEngine *engine;

	mTotalChanInt++;

	engine = lookupEngine(channelId);
	if (!engine) {
		errorMsg("warning: couldn't find engine matching channel %d\n", channelId);
		return;
	}
	engine->takeTimeStamp(true, reinterpret_cast<AbsoluteTime*>(&mIntrTimeStamp));
}

/******************************************************************************************/
/******************************************************************************************/

void VoodooHDADevice::lock(const char *callerName)
{
	if (mVerbose >= 4)
		logMsg("VoodooHDADevice[%p]::lock(%s)\n", this, callerName);
	//ASSERT(mLock);
	IOLockLock(mLock);
}

void VoodooHDADevice::unlock(const char *callerName)
{
	if (mVerbose >= 4)
		logMsg("VoodooHDADevice[%p]::unlock(%s)\n", this, callerName);
	//ASSERT(mLock);
	IOLockUnlock(mLock);
}

__attribute__((visibility("hidden")))
bool VoodooHDADevice::trylock(const char* callerName)
{
	if (mVerbose >= 4)
		logMsg("VoodooHDADevice[%p]::trylock(%s)\n", this, callerName);
	return IOLockTryLock(mLock) != 0;
}

void VoodooHDADevice::assertLock(IOLock *lock, UInt32 type)
{
	lck_mtx_t *mutex;
	ASSERT(lock);
	ASSERT(type); // type can be either LCK_MTX_ASSERT_OWNED or LCK_MTX_ASSERT_NOTOWNED
	mutex = IOLockGetMachLock(lock);
	ASSERT(mutex);
//	lck_mtx_assert(mutex, type);
}

extern "C" {
	extern void *kern_os_malloc(size_t size);
	extern void *kern_os_realloc(void *addr, size_t size);
	extern void kern_os_free(void *addr);
}

__attribute__((visibility("hidden")))
void *VoodooHDADevice::allocMem(size_t size)
{
	void *addr = kern_os_malloc(size);
//	ASSERT(addr); //will check result
	return addr;
}

__attribute__((visibility("hidden")))
void *VoodooHDADevice::reallocMem(void *addr, size_t size)
{
	void *newAddr = kern_os_realloc(addr, size);
//	ASSERT(newAddr); //will check result
	return newAddr;
}

__attribute__((visibility("hidden")))
void VoodooHDADevice::freeMem(void *addr)
{
	ASSERT(addr);
	kern_os_free(addr);
}

DmaMemory *VoodooHDADevice::allocateDmaMemory(mach_vm_size_t size, const char *description, UInt32 cacheOption)
{
	mach_vm_address_t physMask;
	IOBufferMemoryDescriptor *memDesc = NULL;
	DmaMemory *dmaMemory = NULL;
	UInt64 segAddr;
	IOByteCount segLength;
	void* virtAddr;

	ASSERT(size);
	ASSERT(description);

//	logMsg("VoodooHDADevice::allocateDmaMemory(%llu, %s)\n", size, description);

	if (mSupports64Bit)
		physMask = -HDAC_DMA_ALIGNMENT;
	else
		physMask = -HDAC_DMA_ALIGNMENT & UINT32_MAX;
	cacheOption &= kIOMapCacheMask;
	if (!cacheOption) {
		cacheOption = mInhibitCache ? kIOMapInhibitCache : kIOMapDefaultCache;
  }
	memDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			kIOMemoryPhysicallyContiguous | kIODirectionInOut | cacheOption, size, physMask);
	
	if (!memDesc) {
		errorMsg("error: IOBufferMemoryDescriptor::inTaskWithPhysicalMask failed\n");
		goto failed;
	}
	ASSERT(memDesc->getLength() == size);

	/*
	 * Note: memDesc is kIOMemoryAutoPrepare, but just to conform...
	 */
	if (memDesc->prepare() != kIOReturnSuccess) {
		errorMsg("error: IOMemoryDescriptor::prepare failed\n");
		goto failed;
	}

	segAddr = memDesc->getPhysicalSegment(0U, &segLength, 0U);
	if (!segAddr) {
		errorMsg("error: IOBufferMemoryDescriptor::getPhysicalSegment failed\n");
		memDesc->complete();
		goto failed;
	}

	virtAddr = memDesc->getBytesNoCopy();
	ASSERT(virtAddr);
	bzero(virtAddr, size);

	dmaMemory = new DmaMemory;
	dmaMemory->description = description;
	dmaMemory->md = memDesc;
	dmaMemory->size = size;
	dmaMemory->physAddr = segAddr;
	dmaMemory->virtAddr = reinterpret_cast<IOVirtualAddress>(virtAddr);

//	logMsg("%s: allocated %llu bytes DMA memory (phys: %#llx, virt: %p)\n",
//			dmaMemory->description, dmaMemory->size, dmaMemory->physAddr, virtAddr);

	return dmaMemory;

failed:
	RELEASE(memDesc);
	DELETE(dmaMemory);

	return NULL;
}

void VoodooHDADevice::freeDmaMemory(DmaMemory *dmaMemory)
{
	ASSERT(dmaMemory);

	dmaMemory->description = NULL;
	dmaMemory->size = 0;
	dmaMemory->physAddr = 0;
	dmaMemory->virtAddr = 0;

	if (dmaMemory->md)
		dmaMemory->md->complete();
	RELEASE(dmaMemory->md);

	DELETE(dmaMemory);
}

/******************************************************************************************/
/******************************************************************************************/

/*
 * Wrapper function that sends only one command to a given codec
 */
UInt32 VoodooHDADevice::sendCommand(UInt32 verb, nid_t cad)
{
	CommandList cmdList;
	UInt32 response = HDAC_INVALID;

	//assertLock(mLock, LCK_MTX_ASSERT_OWNED);

	cmdList.numCommands = 1;
	cmdList.verbs = &verb;
	cmdList.responses = &response;

	sendCommands(&cmdList, cad);

	return response;
}

/*
 * Send a command list to the codec via the corb. We queue as much verbs as
 * we can and msleep on the codec. When the interrupt get the responses
 * back from the rirb, it will wake us up so we can queue the remaining verbs
 * if any.
 */
void VoodooHDADevice::sendCommands(CommandList *commands, nid_t cad)
{
	Codec *codec;
	int corbReadPtr;
	UInt32 *corb;
	int timeout;
	int retry = mSendRetries > 0 ? mSendRetries : 10;

	if (!mCodecs[cad] || !commands || (commands->numCommands < 1))
		return;
	UInt32 gctl;
	if (mSleepFix && mHwSuspended && ((gctl = readData32(HDAC_GCTL)) == 0xffffffffU || !(gctl & HDAC_GCTL_CRST))) {
		/* x3l (sleepfix): between suspend() and resume() the link is in reset (or the controller in D3, reads all
		 * ones); a verb would busy-wait up to 20 ms with mLock held */
		for (int i = 0; i < commands->numCommands; i++)
			if (commands->responses)
				commands->responses[i] = HDAC_INVALID;
		return;
	}

	codec = mCodecs[cad];
	if (codec->restorePending) {
		/* d5: display codec unpowered since the last link reset (restore deferred): it cannot answer */
		for (int i = 0; i < commands->numCommands; i++)
			if (commands->responses)
				commands->responses[i] = HDAC_INVALID;
		return;
	}
	codec->commands = commands;
	codec->numRespReceived = 0;
	codec->numVerbsSent = 0;
	corb = (UInt32 *) mCorbMem->virtAddr;

	do {
		if (codec->numVerbsSent != commands->numCommands) {
			/* Queue as many verbs as possible */
			corbReadPtr = readData16(HDAC_CORBRP);
			while ((codec->numVerbsSent != commands->numCommands) &&
					(((mCorbWritePtr + 1) % mCorbSize) != corbReadPtr)) {
				mCorbWritePtr++;
				mCorbWritePtr %= mCorbSize;
				corb[mCorbWritePtr] = commands->verbs[codec->numVerbsSent++];
			}

			/* Send the verbs to the codecs */
			writeData16(HDAC_CORBWP, mCorbWritePtr);
		}

#if 0
		/*
		 * Lock testing code
		 */
		if (IOLockTryLock(mLock)) {
			IOLog("%s: Was unlocked, should have been locked!!\n", __FUNCTION__);
			IOLockUnlock(mLock);
		}
#endif
		timeout = 200;
		while ((rirbFlush() == 0) && --timeout)
			IODelay(10);
	} while (((codec->numVerbsSent != commands->numCommands) ||
			(codec->numRespReceived != commands->numCommands)) && --retry);

	if (retry == 0 && !mSendQuiet)
		errorMsg("TIMEOUT cad=%d, numcmd=%d, sent=%d, received=%d, first verb=0x%x\n", cad, commands->numCommands,
				codec->numVerbsSent, codec->numRespReceived, commands->verbs[0]);

	codec->commands = NULL;
	codec->numRespReceived = 0;
	codec->numVerbsSent = 0;

	unsolqFlush();
}

/*
 * Initialize the corb registers for operations but do not start it up yet.
 * The CORB engine must not be running when this function is called.
 */
void VoodooHDADevice::initCorb()
{
	UInt8 corbSizeReg;
	UInt64 corbPhysAddr;

//	logMsg("VoodooHDADevice[%p]::initCorb\n", this);

	/* Setup the CORB size. */
	switch (mCorbSize) {
	case 256:
		corbSizeReg = HDAC_CORBSIZE_CORBSIZE(HDAC_CORBSIZE_CORBSIZE_256);
		break;
	case 16:
		corbSizeReg = HDAC_CORBSIZE_CORBSIZE(HDAC_CORBSIZE_CORBSIZE_16);
		break;
	case 2:
		corbSizeReg = HDAC_CORBSIZE_CORBSIZE(HDAC_CORBSIZE_CORBSIZE_2);
		break;
	default:
		BUG("invalid CORB size");
	}
	writeData8(HDAC_CORBSIZE, corbSizeReg);

	/* Setup the CORB Address in the hdac */
	corbPhysAddr = (uint64_t)mCorbMem->physAddr;
	writeData32(HDAC_CORBLBASE, (UInt32) corbPhysAddr);
	writeData32(HDAC_CORBUBASE, (UInt32) (corbPhysAddr >> 32));

	/* Set the WP and RP */
	mCorbWritePtr = 0;
	writeData16(HDAC_CORBWP, mCorbWritePtr);
	writeData16(HDAC_CORBRP, HDAC_CORBRP_CORBRPRST);
  IODelay(1000);
	/* The HDA specification indicates that the CORBRPRST bit will always
	 * read as zero. Unfortunately, it seems that at least the 82801G
	 * doesn't reset the bit to zero, which stalls the corb engine.
	 * manually reset the bit to zero before continuing. */
	writeData16(HDAC_CORBRP, 0);
  IODelay(1000);

#if 0
	/* Enable CORB error reporting */
	writeData8(HDAC_CORBCTL, HDAC_CORBCTL_CMEIE);
#endif
}

/*
 * Initialize the rirb registers for operations but do not start it up yet.
 * The RIRB engine must not be running when this function is called.
 */
void VoodooHDADevice::initRirb()
{
	UInt8 rirbSizeReg;
	UInt64 rirbPhysAddr;

//	logMsg("VoodooHDADevice[%p]::initRirb\n", this);

	/* Setup the RIRB size. */
	switch (mRirbSize) {
	case 256:
		rirbSizeReg = HDAC_RIRBSIZE_RIRBSIZE(HDAC_RIRBSIZE_RIRBSIZE_256);
		break;
	case 16:
		rirbSizeReg = HDAC_RIRBSIZE_RIRBSIZE(HDAC_RIRBSIZE_RIRBSIZE_16);
		break;
	case 2:
		rirbSizeReg = HDAC_RIRBSIZE_RIRBSIZE(HDAC_RIRBSIZE_RIRBSIZE_2);
		break;
	default:
		BUG("invalid RIRB size");
	}
	writeData8(HDAC_RIRBSIZE, rirbSizeReg);

	/* Setup the RIRB Address in the hdac */
	rirbPhysAddr = mRirbMem->physAddr;
	writeData32(HDAC_RIRBLBASE, (UInt32) rirbPhysAddr);
	writeData32(HDAC_RIRBUBASE, (UInt32) (rirbPhysAddr >> 32));

	/* Setup the WP and RP */
	mRirbReadPtr = 0;
	writeData16(HDAC_RIRBWP, HDAC_RIRBWP_RIRBWPRST);

	/* Setup the interrupt threshold */
	writeData16(HDAC_RINTCNT, mRirbSize / 2);

	/* Enable Overrun and response received reporting */
#if 0
	writeData8(HDAC_RIRBCTL, HDAC_RIRBCTL_RIRBOIC | HDAC_RIRBCTL_RINTCTL);
#else
	writeData8(HDAC_RIRBCTL, HDAC_RIRBCTL_RINTCTL);
#endif
}

/*
 * Startup the corb DMA engine
 */
void VoodooHDADevice::startCorb()
{
	UInt32 corbCtl;
	corbCtl = readData8(HDAC_CORBCTL);
	corbCtl |= HDAC_CORBCTL_CORBRUN;
	writeData8(HDAC_CORBCTL, corbCtl);
}

/*
 * Startup the rirb DMA engine
 */
void VoodooHDADevice::startRirb()
{
	UInt32 rirbCtl;
	rirbCtl = readData8(HDAC_RIRBCTL);
	rirbCtl |= HDAC_RIRBCTL_RIRBDMAEN;
	writeData8(HDAC_RIRBCTL, rirbCtl);
}

/********************************************************************************************/
/********************************************************************************************/

int VoodooHDADevice::rirbFlush()
{
	RirbResponse *rirbBase;
	UInt8 rirbWritePtr;
	int ret;

	rirbBase = (RirbResponse *) mRirbMem->virtAddr;
	rirbWritePtr = readData8(HDAC_RIRBWP);

	ret = 0;
	while (mRirbReadPtr != rirbWritePtr) {
		RirbResponse *rirb;
		Codec *codec;
		CommandList *commands;
		nid_t cad;
		UInt32 resp;

		mRirbReadPtr++;
		mRirbReadPtr %= mRirbSize;
		rirb = &rirbBase[mRirbReadPtr];
		cad = HDAC_RIRB_RESPONSE_EX_SDATA_IN(rirb->response_ex);
		if ((cad < 0) || (cad >= HDAC_CODEC_MAX) || !mCodecs[cad])
			continue;
		resp = rirb->response;
		codec = mCodecs[cad];
		commands = codec->commands;
		if (rirb->response_ex & HDAC_RIRB_RESPONSE_EX_UNSOLICITED) {
			/* Store both the tag (bits [31:26]) and the full response
			 * so HDMI/DP flag bits [1:0] are available to handleUnsolicited().
			 * Queue format: even slot = (cad << 16) | tag, odd slot = resp */
			mUnsolq[mUnsolqWritePtr++] = (cad << 16) | ((resp >> 26) & 0xffff);
			mUnsolqWritePtr %= HDAC_UNSOLQ_MAX;
			mUnsolq[mUnsolqWritePtr++] = resp;
			mUnsolqWritePtr %= HDAC_UNSOLQ_MAX;
		} else if (commands && (commands->numCommands > 0) &&
				(codec->numRespReceived < commands->numCommands))
			commands->responses[codec->numRespReceived++] = resp;
		ret++;
	}
		//Slice
	UInt32 rirbCtl;
	rirbCtl = readData8(HDAC_GCTL);
	rirbCtl |= HDAC_GCTL_FCNTRL;
	writeData8(HDAC_GCTL, rirbCtl);
	
	return ret;
}

int VoodooHDADevice::unsolqFlush()
{
	int ret = 0;

	if (mUnsolqState == HDAC_UNSOLQ_READY) {
		mUnsolqState = HDAC_UNSOLQ_BUSY;
		while (mUnsolqReadPtr != mUnsolqWritePtr) {
			nid_t cad;
			UInt32 tag, resp;
			cad = mUnsolq[mUnsolqReadPtr] >> 16;
			tag = mUnsolq[mUnsolqReadPtr++] & 0xffff;
			mUnsolqReadPtr %= HDAC_UNSOLQ_MAX;
			resp = mUnsolq[mUnsolqReadPtr++];
			mUnsolqReadPtr %= HDAC_UNSOLQ_MAX;
			handleUnsolicited(mCodecs[cad], tag, resp);
			ret++;
		}
		mUnsolqState = HDAC_UNSOLQ_READY;
	}

	return ret;
}


static inline bool shouldUseAmdLegacyPolarisHDMIFallback(VoodooHDAFramebufferNotifier *notifier,
                                                         IOPCIDevice *hdaDevice,
                                                         UInt32 packedControllerId)
{
  if ((packedControllerId & 0xFFFFU) != ATI_VENDORID)
    return false;
  /* Prefer runtime GPU-family detection from the framebuffer GPU PCI function.
   * This is the only reliable way to distinguish Polaris from Vega/RDNA when
   * AMD reuses or board vendors vary the separate HDA audio function ID. */
  if (notifier) {
    VoodooHDAAMDGPUFamily family = kVoodooHDAAMDGPUUnknown;
    UInt16 gpuDeviceId = 0;
    if (notifier->detectedAMDGPUFamily(&family, &gpuDeviceId))
      return family == kVoodooHDAAMDGPUClassicPolaris;
  }
  
  VoodooHDAAMDGPUFamily family = kVoodooHDAAMDGPUUnknown;
  UInt16 gpuDeviceId = 0;
  /*
   *  FIXME: This complex search should be done once and result cached,
   *    not every time presence detection triggers an interrupt.
   */
  if (detectSiblingAmdGpuForHDAPolicy(hdaDevice, &family, &gpuDeviceId))
    return family == kVoodooHDAAMDGPUClassicPolaris;
  
  /* Early-boot fallback before any framebuffer/IODisplay has matched.  Keep this
   * deliberately narrow so Vega/Radeon VII/RDNA cards stay on the modern
   * EDID-driven path. */
  return isAmdLegacyPolarisHdaController(packedControllerId);
}

/*
 * Unsolicited messages handler.
 * For HDMI/DP pins, resp bits [1:0] carry flags:
 *   bit 0 = presence change, bit 1 = ELD/status change.
 * For analog pins, only presence (bit 0) is meaningful.
 * (Based on FreeBSD hdaa_unsol_intr)
 */
void VoodooHDADevice::updateHDMIEnginePresence()
{
  /* First pass: read pin sense for all engines and find which have presence.
   * ATI codecs may report stale presence on previously-connected pins,
   * so count total presence to detect the "cable moved" scenario. */
  bool presence[16] = {};
  UInt32 pinSenses[16] = {};
  int presenceCount = 0;
  int firstPresenceIdx = -1;
  nid_t presentPins[16] = {};
  int presentPinCount = 0;
  nid_t preferredPin = (nid_t)-1;
  bool havePreferredPin = false;
  int hdmiEngineCount = (mNumHDMIEngines > 16) ? 16 : mNumHDMIEngines;
  bool legacyPolarisRecovery = shouldUseAmdLegacyPolarisHDMIFallback(mFBNotifier, mPciNub, mDeviceId);
  
  if (hdmiEngineCount < 0)
    hdmiEngineCount = 0;
  
  for (int i = 0; i < hdmiEngineCount; i++) {
    HDMIEngineSlot *slot = &mHDMIEngines[i];
    if (!slot->engine) continue;
    slot->mirrorCandidate = false;
    if (slot->cad < 0 || slot->cad >= HDAC_CODEC_MAX) {
      presence[i] = false;
      continue;
    }
    pinSenses[i] = sendCommand(HDA_CMD_GET_PIN_SENSE(slot->cad, slot->pinNid), slot->cad);
 //   Codec *codec = mCodecs[slot->cad];
    if (pinSenses[i] == HDAC_INVALID) pinSenses[i] = 0U;
    bool hasPresence = (pinSenses[i] & (1U << 31)) != 0;
 //   bool eldValid = (pinSenses[i] & HDA_CMD_GET_PIN_SENSE_ELD_VALID) != 0;

    presence[i] = hasPresence;
    if (presence[i]) {
      presenceCount++;
      if (presentPinCount < 16)
        presentPins[presentPinCount++] = slot->pinNid;
      if (firstPresenceIdx < 0)
        firstPresenceIdx = i;
    }
  }
  
  /* If the framebuffer notifier has EDID for a concrete IOFramebuffer, let it
   * choose the physical HDA pin.  Some Polaris cards report no reliable
   * HDA pin-sense bits until the display pipe is enabled, while others report
   * stale ELD/presence on every pin.  Therefore query the notifier even when
   * presenceCount is 0 or 1 and pass the full ATI HDMI pin list as fallback. */
  if (mFBNotifier && hdmiEngineCount > 0) {
    nid_t candidatePins[16] = {};
    int candidatePinCount = 0;
    int cad = -1;
    if (presentPinCount > 0) {
      for (int p = 0; p < presentPinCount && candidatePinCount < 16; p++)
        candidatePins[candidatePinCount++] = presentPins[p];
    }
    for (int i = 0; i < hdmiEngineCount; i++) {
      HDMIEngineSlot *slot = &mHDMIEngines[i];
      Codec *codec = (slot->cad >= 0 && slot->cad < HDAC_CODEC_MAX) ? mCodecs[slot->cad] : NULL;
      if (!codec || !isAtiHdmiCodec(codec))
        continue;
      if (cad < 0)
        cad = slot->cad;
      bool already = false;
      for (int p = 0; p < candidatePinCount; p++) {
        if (candidatePins[p] == slot->pinNid) { already = true; break; }
      }
      if (!already && candidatePinCount < 16)
        candidatePins[candidatePinCount++] = slot->pinNid;
    }
    if (cad >= 0 && candidatePinCount > 0)
      havePreferredPin = mFBNotifier->getPreferredConnectedPin(cad, candidatePins, candidatePinCount, &preferredPin);
  }
  
  /*
   * RX4xx/RX5xx/Polaris recovery rule:
   * If a legacy Polaris-class AMD controller reports stale/cached HDA pins, the
   * EDID-backed IOFramebuffer index may not be the same as the physical HDA pin
   * that actually carries audio.  A single forced visible pin can therefore hide
   * the working route.  Keep one Sound output visible, but mirror stream setup to
   * every other ATI HDMI candidate pin for this legacy group.
   *
   * Do not apply this forced fallback to Navi/RDNA1 RX5500/5600/5700 or
   * Navi/RDNA2 RX6600/6650/6700/6750/6800/6900/6950; those cards keep the
   * EDID/framebuffer-driven path because RX6600 is already validated and the
   * Navi connector order is more reliable than Polaris stale pin-sense.
   */
  if (legacyPolarisRecovery) {
    if (mVerbose >= 1) {
      IOLog("VoodooHDA ATI DBG: legacy Polaris HDMI recovery single visible with candidate mirrors presenceCount=%d preferred=%d controller=0x%08x family=%s\n",
            presenceCount, havePreferredPin ? preferredPin : -1, (unsigned)mDeviceId,
            mFBNotifier ? mFBNotifier->detectedAMDGPUFamilyName() : "HDA fallback");
    }
  }
  
  /* On modern AMD, once an HDMI engine has been published, keep using that
   * engine as the single CoreAudio-facing output.  Legacy Polaris recovery
   * intentionally skips this collapse because the guessed single pin can be
   * the silent one.
   */
  nid_t visiblePin = preferredPin;
  bool haveVisiblePin = havePreferredPin;
  if (legacyPolarisRecovery) {
    haveVisiblePin = false;
    visiblePin = (nid_t)-1;
    // 🔧 FIX: Сначала используем preferredPin из framebuffer notifier (обычно pin=9)
    if (havePreferredPin) {
      visiblePin = preferredPin;
      haveVisiblePin = true;
      if (mVerbose >= 1)
        IOLog("VoodooHDA ATI DBG: legacy Polaris using preferredPin=%d from framebuffer\n", visiblePin);
    } else {
      for (int pass = 0; pass < 2 && !haveVisiblePin; pass++) {
        for (int i = 0; i < hdmiEngineCount; i++) {
          HDMIEngineSlot *slot = &mHDMIEngines[i];
          Codec *codec = (slot->cad >= 0 && slot->cad < HDAC_CODEC_MAX) ? mCodecs[slot->cad] : NULL;
          if (!slot->engine || !codec || !isAtiHdmiCodec(codec))
            continue;
          if (pass == 0 && !presence[i])
            continue;
          visiblePin = slot->pinNid;
          haveVisiblePin = true;
          break;
        }
      }
    }
    if (haveVisiblePin && mVerbose >= 1)
      IOLog("VoodooHDA ATI DBG: legacy Polaris HDMI recovery visible pin=%d with mirrored candidates\n",
            visiblePin);
  } else {
    for (int i = 0; i < hdmiEngineCount; i++) {
      HDMIEngineSlot *slot = &mHDMIEngines[i];
      Codec *codec = (slot->cad >= 0 && slot->cad < HDAC_CODEC_MAX) ? mCodecs[slot->cad] : NULL;
      if (!slot->engine || !slot->activated || !codec || !isAtiHdmiCodec(codec))
        continue;
      visiblePin = slot->pinNid;
      haveVisiblePin = true;
      break;
    }
    if (!haveVisiblePin && firstPresenceIdx >= 0) {
      visiblePin = mHDMIEngines[firstPresenceIdx].pinNid;
      haveVisiblePin = true;
    }
  }
  
  /* Second pass: update status and inject ELD */
  for (int i = 0; i < hdmiEngineCount; i++) {
    HDMIEngineSlot *slot = &mHDMIEngines[i];
    if (!slot->engine) continue;
    if (slot->cad < 0 || slot->cad >= HDAC_CODEC_MAX)
      continue;
    
    Codec *slotCodec = mCodecs[slot->cad];
    bool atiHDMI = slotCodec && isAtiHdmiCodec(slotCodec);
    bool effectivePresence = presence[i];
    
    /* AMD connected-only policy:
     * Prefer the pin backed by a real online IOFramebuffer/IODisplay EDID.
     * This is used for Polaris RX4xx/RX5xx, Navi/RDNA1 RX5xxx and Navi/RDNA2
     * RX6xxx.  In legacy Polaris recovery mode, publish one ATI HDMI pin and
     * mirror the hidden candidates instead of forcing only one physical route. */
    if (atiHDMI) {
      if (legacyPolarisRecovery) {
        effectivePresence = (haveVisiblePin && slot->pinNid == visiblePin);
        if (haveVisiblePin && slot->pinNid != visiblePin) {
          slot->mirrorCandidate = true;
          if (mFBNotifier)
            mFBNotifier->injectELDIntoPinIfReady(slot->cad, slot->pinNid);
          if (mVerbose >= 2) {
            IOLog("VoodooHDA ATI DBG: HDMI recovery mirror candidate pin=%d visiblePin=%d\n",
                  slot->pinNid, visiblePin);
          }
        }
      } else if (haveVisiblePin)
        effectivePresence = (slot->pinNid == visiblePin);
      else if (presenceCount > 1 && i != firstPresenceIdx)
        effectivePresence = false;
    }
    
    bool hasPresence = effectivePresence;
    
    if (hasPresence && mNotificationObj) {
	    const char* monitorName = static_cast<const char*>(NULL);
	    uint32_t connectorType = 0U;
	    uint32_t mask = getMonitorNameAndConnectorType(mNotificationObj, slot->cad, slot->pinNid, &monitorName, &connectorType);
	    if (mask & 3U) {
		    IOReturn ret;
		    uint32_t portType = (connectorType == 0x400U ? kIOAudioDeviceTransportTypeDisplayPort : kIOAudioDeviceTransportTypeHdmi);
		    logMsg("VoodooHDA HDMI: mask 0x%x, Monitor Name %s, Connector Type 0x%x\n", mask, monitorName, connectorType);
		    slot->engine->setPinNameForDigital(monitorName, portType, mask);

		    if (!slot->activated) {
			    if (!(mask & 1U))
				    (void) setHDMIEngineDisplayName(mFBNotifier, slot, false);
			    logMsg("VoodooHDA DBG: HDMI hot-plug: activating engine for pin=%d\n", slot->pinNid);
			    ret = activateAudioEngine(slot->engine);
			    logMsg("VoodooHDA DBG: HDMI hot-plug: activateAudioEngine ret=0x%x\n", ret);
			    if (ret == kIOReturnSuccess)
				    slot->activated = true;
			    continue;
		    }
	    }
    }
    if (hasPresence && !slot->activated) {
      (void) setHDMIEngineDisplayName(mFBNotifier, slot, false);
      if (mVerbose >= 1)
        IOLog("VoodooHDA DBG: HDMI hot-plug: activating engine for pin=%d\n", slot->pinNid);
      if (slot->channel) {
        FunctionGroup *funcGroup = slot->channel->funcGroup;
        if (funcGroup) {
          Widget *widget = widgetGet(funcGroup, slot->pinNid);
          if (widget) {
            bool isDP = HDA_PARAM_PIN_CAP_DP(widget->pin.cap);
            if (isDP) {
              slot->engine->mPortType = kIOAudioDeviceTransportTypeDisplayPort;
            } else {
              slot->engine->mPortType = kIOAudioDeviceTransportTypeHdmi;
            }
          } else {
            IOLog("VoodooHDA ATI DBG: no such widget\n");
          }
        } else {
          IOLog("VoodooHDA ATI DBG: no such funcGroup\n");
        }
      } else {
        IOLog("VoodooHDA ATI DBG: no such channel\n");
      }
      /*
       * Note: the name returned by setHDMIEngineDisplayName() is never NULL and
       *   the following invokes VoodooHDAEngine::initHardware() which calls setDescription()
       */
      IOReturn ret = activateAudioEngine(slot->engine);
      if (mVerbose >= 1)
        IOLog("VoodooHDA DBG: HDMI hot-plug: activateAudioEngine ret=0x%x\n", ret);
      if (ret == kIOReturnSuccess)
        slot->activated = true;
    }
    
    if (hasPresence && mFBNotifier) {
      mFBNotifier->injectELDIntoPinIfReady(slot->cad, slot->pinNid);
      mFBNotifier->ensureAudioPipeEnabled(slot->cad, slot->pinNid);
    }
    
    /* When cable is removed, tell the GPU to stop the audio pipe so it
     * can power-gate the display engine and reduce power consumption.
     * ATI HDMI codecs always report presence=0 (bit 31) even when a display
     * is connected — they set ELD_VALID (bit 1) instead.  Only disable the
     * audio pipe for ATI when ELD_VALID is also 0, meaning truly disconnected. */
    if (!hasPresence && mFBNotifier) {
      /*
       * Do not disable AMD/ATI framebuffer audio pipes from the HDA side.
       * RX4xx/RX5xx/RX5xxx/RX6xxx AMD cards can report stale pin sense while
       * the display pipe is still valid; disabling here can kill HDMI audio or
       * trigger black-screen during hotplug/sleep-wake.  Non-ATI paths keep the
       * normal disable behavior.
       */
      bool disablePipe = !atiHDMI;
      Codec *codec = mCodecs[slot->cad];
      if (codec && isAtiHdmiCodec(codec)) {
        bool eldValid = (pinSenses[i] & (1U << 1)) != 0;
        if (mVerbose >= 2) {
          IOLog("VoodooHDA ATI DBG: updatePresence pin=%d pinSense=0x%08x ELD_VALID=%d disablePipe=0 preferred=%d\n",
                slot->pinNid, (unsigned)pinSenses[i], eldValid,
                legacyPolarisRecovery ? 3 : (havePreferredPin ? 1 : 0));
        }
      }
      if (disablePipe)
        mFBNotifier->disableAudioPipeForPin(slot->cad, slot->pinNid);
    }
  }
}

void VoodooHDADevice::handleUnsolicited(Codec *codec, UInt32 tag, UInt32 resp)
{
  FunctionGroup *funcGroup = NULL;
  
  if (!codec)
    return;
  
  for (int i = 0; i < codec->numFuncGroups; i++) {
    if (codec->funcGroups[i].nodeType == HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO) {
      funcGroup = &codec->funcGroups[i];
      break;
    }
  }
  
  if (!funcGroup)
    return;
  
  switch (tag) {
    case HDAC_UNSOLTAG_EVENT_HP:
    {
      /*
       * Determine flags based on pin type (FreeBSD pattern).
       * HDMI/DP: flags = resp & 0x03 (presence + ELD change)
       * Analog:  flags = 0x01 (presence only)
       */
      int flags = 0x01; /* default: presence only */
      
      /* Check if any HDMI/DP pin uses this tag — if so, extract both flags */
//      for (int j = funcGroup->startNode; j < funcGroup->endNode; j++) {
//        Widget *w = widgetGet(funcGroup, j);
//        if (!w || w->enable == 0 || w->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX)
//          continue;
//        if (HDA_PARAM_PIN_CAP_DP(w->pin.cap) || HDA_PARAM_PIN_CAP_HDMI(w->pin.cap)) {
//          flags = resp & 0x03;
//          break;
//        }
//      }
      if (mVerbose >= 2) {
        IOLog("VoodooHDA DBG: unsol tag=0x%x resp=0x%08x flags=0x%x\n",
              (unsigned)tag, (unsigned)resp, flags);
      }
      if (mPmIdle && pmManaged(codec)) {
        /* vhda-pm: codec asleep; wake it from the pm timer (needs mLock dropped around mixerResume) */
        mPmWakeReq = true;
        pmArm(1);
        break;
      }
      switchHandler(funcGroup, false);
      /* Presence change — standard jack switching */
//      if (flags & 0x01) {
//        updateHDMIEnginePresence();
//      }
//      
//      /* ELD change — re-read ELD for HDMI/DP pins */
//      if (flags & 0x02) {
//        for (int j = funcGroup->startNode; j < funcGroup->endNode; j++) {
//          Widget *w = widgetGet(funcGroup, j);
//          if (!w || w->enable == 0 || w->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX)
//            continue;
//          if (!HDA_PARAM_PIN_CAP_DP(w->pin.cap) && !HDA_PARAM_PIN_CAP_HDMI(w->pin.cap))
//            continue;
//          IOLog("VoodooHDA DBG: ELD change event, re-reading ELD for nid=%d\n", w->nid);
//          hdaa_eld_handler(w);
//        }
//      }
      break;
    }
    case HDAC_UNSOLTAG_EVENT_HDMI:
    {
      // Обработка HDMI/DP событий
      IOLog("VoodooHDA DBG: unsol tag=HDMI resp=0x%08x\n", (unsigned)resp);
      
      // Извлекаем флаги (bit 0 = presence change, bit 1 = ELD change)
      int flags = resp & 0x03;
      
      // Presence change — обновляем состояние HDMI-движков
      if (flags & 0x01) {
        updateHDMIEnginePresence();
      }
      
      // ELD change — перечитываем ELD для HDMI/DP пинов
      if (flags & 0x02) {
        for (int j = funcGroup->startNode; j < funcGroup->endNode; j++) {
          Widget *w = widgetGet(funcGroup, j);
          if (!w || w->enable == 0 || w->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX)
            continue;
          if (!HDA_PARAM_PIN_CAP_DP(w->pin.cap) && !HDA_PARAM_PIN_CAP_HDMI(w->pin.cap))
            continue;
          IOLog("VoodooHDA DBG: ELD change event, re-reading ELD for nid=%d\n", w->nid);
          hdaa_eld_handler(w);
        }
      }
      break;
    }
      
    default:
      errorMsg("Unknown unsol tag: 0x%08lx!, cad %d, full response 0x%x\n", (long unsigned int)tag, codec->cad, resp);
      break;
  }
}


/********************************************************************************************/

int VoodooHDADevice::handleStreamInterrupt(Channel *channel)
{
	if (!(channel->flags & HDAC_CHN_RUNNING))
		return 0;

	/* XXX to be removed */
  UInt32 res = readData8(channel->off + HDAC_SDSTS);

	/* XXX to be removed */
	if (res & (HDAC_SDSTS_DESE | HDAC_SDSTS_FIFOE))
		errorMsg("PCMDIR_%s intr triggered beyond stream boundary: %08lx\n",
				(channel->direction == PCMDIR_PLAY) ? "PLAY" : "REC", (long unsigned int)res);

	writeData8(channel->off + HDAC_SDSTS, HDAC_SDSTS_DESE | HDAC_SDSTS_FIFOE | HDAC_SDSTS_BCIS);

	/* XXX to be removed */
	if (res & HDAC_SDSTS_BCIS)
		return 1;
  

	return 0;
}

/* Make room for possible 4096 playback/record channels, in 100 years to come. */

#define HDAC_TRIGGER_NONE	0x00000000
#define HDAC_TRIGGER_PLAY	0x00000fff
#define HDAC_TRIGGER_REC	0x00fff000
#define HDAC_TRIGGER_UNSOL	0x80000000

void VoodooHDADevice::handleInterrupt()
{
	UInt32 status, trigger;

	mTotalInt++;
	status = OSBitAndAtomic(0U, &mIntStatus);
	while (HDA_FLAG_MATCH(status, HDAC_INTSTS_GIS)) {

		trigger = 0;
		
		LOCK();

		/* Was this a controller interrupt? */
		if (HDA_FLAG_MATCH(status, HDAC_INTSTS_CIS)) {
			UInt8 rirbStatus = readData8(HDAC_RIRBSTS);
			/* Get as many responses that we can */
			while (HDA_FLAG_MATCH(rirbStatus, HDAC_RIRBSTS_RINTFL)) {
				writeData8(HDAC_RIRBSTS, HDAC_RIRBSTS_RINTFL);
				if (rirbFlush() != 0)
					trigger |= HDAC_TRIGGER_UNSOL;
				rirbStatus = readData8(HDAC_RIRBSTS);
			}
		}

		if (status & HDAC_INTSTS_SIS_MASK) {
			for (int i = 0; i < mNumChannels; i++) {
				if ((status & (1 << (mChannels[i].off >> 5))) &&
				    (handleStreamInterrupt(&mChannels[i]) != 0))
					trigger |= (1 << i);
			}
		}

		for (int i = 0; i < mNumChannels; i++)
			if (trigger & (1 << i))
				handleChannelInterrupt(i);
		if (trigger & HDAC_TRIGGER_UNSOL)
			unsolqFlush();

		UNLOCK();

		status = OSBitAndAtomic(0U, &mIntStatus);
	}
}

__attribute__((visibility("hidden")))
void VoodooHDADevice::timeoutOccurred(OSObject *owner, IOTimerEventSource *source)
{
	VoodooHDADevice *device = OSDynamicCast(VoodooHDADevice, owner);
	if (!device)
		return;

  if (device->mVerbose >= 4)
    device->logMsg("total interrupts: %lld (%lld channel interrupts)\n", device->mTotalInt,
			device->mTotalChanInt);

	if (device->mSleepFix && device->mHwSuspended)
		return;	/* kext-audit: asleep; resume() re-arms */

	if (device->mLateProbeTicks > 0) {
		device->mLateProbeTicks--;
		/* hdmi-audio x3, mode 3: if the display codec has not shown up 30 s / 2 min after start, reset the link
		 * once more (the suspend/resume sequence), only while no stream runs */
		if (device->mLateProbeMode >= 3 && device->mRelinksLeft > 0 && device->mRelinkAt > 0 &&
				device->mLateProbeTicks <= device->mRelinkAt && !device->intelCodecProbed())
			device->relinkForLateCodec();
		device->lateProbeCodecs();
	}

	device->lock(__FUNCTION__);
	if (device->mSleepFix && device->mHwSuspended) {	/* suspend() ran while we waited for mLock */
		device->unlock(__FUNCTION__);
		return;
	}
	device->restorePendingCodecsLocked();	/* d5 */
	device->intelHdmiPollPresence();
	if (device->mMicLedDirty && device->mMicLedMode && !device->mPmIdle)	/* micmute-led x3m: after a wake */
		device->mMicLedDirty = !device->micLedWrite(device->mMicLedMode, device->mMicLedState);
	device->unlock(__FUNCTION__);
	if (device->mLateProbeMode)
		device->headsetMicPoll();	/* x3d: the combo-jack mic is visible only with a headset plugged */

	device->mPollTick++;
	if (device->mSleepFix && device->mHwSuspended)
		return;
	if (device->mSleepFix)
		device->armPollTimer(device->mLateProbeTicks > 0 ? 2000 : 10000);
	else
		source->setTimeoutMS(device->mLateProbeTicks > 0 ? 2000 : 10000);
}

/* kext-audit x3k-a1: re-arm with leeway (20 %) so the kernel can coalesce the poll with other wakeups */
void VoodooHDADevice::armPollTimer(UInt32 ms)
{
	if (!mTimerSource)
		return;
	AbsoluteTime interval, leeway;
	nanoseconds_to_absolutetime((UInt64)ms * 1000000ULL, &interval);
	nanoseconds_to_absolutetime((UInt64)ms * 200000ULL, &leeway);
	mTimerSource->setTimeout(kIOTimeOptionsWithLeeway, interval, leeway);
}

/********************************************************************************************/
/********************************************************************************************/

int VoodooHDADevice::audioCtlOssMixerInit(PcmDevice *pcmDevice)
{
	FunctionGroup *funcGroup = pcmDevice->funcGroup;
	AudioControl *control;
  UInt32 mask, recmask; //, id;
	int softpcmvol;

//	logMsg("VoodooHDADevice[%p]::audioCtlOssMixerInit(%p)\n", this, pcmDevice);

	/* Make sure that in case of soft volume it won't stay muted. */
	for (int i = 0; i < SOUND_MIXER_NRDEVICES; i++) {
		pcmDevice->left[i] = 100;
		pcmDevice->right[i] = 100;
	}

	mask = 0;
	recmask = 0;
	/*id = CODEC_ID(funcGroup->codec); */

	/* Declare EAPD as ogain control. */
	if (pcmDevice->playChanId >= 0) {
		for (int i = funcGroup->startNode; i < funcGroup->endNode; i++) {
			Widget *widget = widgetGet(funcGroup, i);
			if (!widget || (widget->enable == 0))
				continue;
			if ((widget->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX) ||
			    	(widget->params.eapdBtl == HDAC_INVALID) ||
					(widget->bindAssoc != mChannels[pcmDevice->playChanId].assocNum))
				continue;
			mask |= SOUND_MASK_OGAIN;
			break;
		}
	}

	/* Declare volume controls assigned to this association. */
	control = NULL;
	for (int i = 0; (control = audioCtlEach(funcGroup, i)); i++) {
		if (control->enable == 0)
			continue;
		if (((pcmDevice->playChanId >= 0) &&
				(control->widget->bindAssoc == mChannels[pcmDevice->playChanId].assocNum)) ||
		    	((pcmDevice->recChanId >= 0) &&
				(control->widget->bindAssoc == mChannels[pcmDevice->recChanId].assocNum)) ||
				((control->widget->bindAssoc == -2) && (pcmDevice->index == 0)))
			mask |= control->ossmask;
	}

	/* Declare record sources available to this association. */
	if (pcmDevice->recChanId >= 0) {
		Channel *channel = &mChannels[pcmDevice->recChanId];
		for (int i = 0; channel->io[i] != -1; i++) {
			Widget *widget = widgetGet(funcGroup, channel->io[i]);
			if (!widget || (widget->enable == 0))
				continue;
			for (int j = 0; j < widget->nconns; j++) {
				Widget *childWidget;
				if (widget->connsenable[j] == 0)
					continue;
				childWidget = widgetGet(funcGroup, widget->conns[j]);
				if (!childWidget || (childWidget->enable == 0))
					continue;
				if ((childWidget->bindAssoc != mChannels[pcmDevice->recChanId].assocNum) &&
						(childWidget->bindAssoc != -2))
					continue;
				recmask |= childWidget->ossmask;
			}
		}
	}

	/* Declare soft PCM volume if needed. */
	if (pcmDevice->playChanId >= 0 && !pcmDevice->digital) {
		control = NULL;
		if ((mask & SOUND_MASK_PCM) == 0 ||
				(funcGroup->audio.quirks & HDA_QUIRK_SOFTPCMVOL)) {
			softpcmvol = 1;
			mask |= SOUND_MASK_PCM;
		} else {
			softpcmvol = 0;
			for (int i = 0; (control = audioCtlEach(funcGroup, i)); i++) {
				if (control->enable == 0)
					continue;
				if ((control->widget->bindAssoc != mChannels[pcmDevice->playChanId].assocNum) &&
				    	((control->widget->bindAssoc != -2) || (pcmDevice->index != 0)))
					continue;
				if (!(control->ossmask & SOUND_MASK_PCM))
					continue;
				if (control->step > 0)
					break;
			}
		}

		if ((softpcmvol == 1) || !control) {
#if 0
			pcm_setflags(pcmDevice->dev, pcm_getflags(pcmDevice->dev) | SD_F_SOFTPCMVOL);
#else
//			logMsg("XXX pcm_setflags SD_F_SOFTPCMVOL\n");
#endif
//			logMsg("%s Soft PCM volume\n", (softpcmvol == 1) ? "Forcing" : "Enabling");
		}
	}

	/* Declare master volume if needed. */
	if (pcmDevice->playChanId >= 0) {
		if ((mask & (SOUND_MASK_VOLUME | SOUND_MASK_PCM)) == SOUND_MASK_PCM) {
			mask |= SOUND_MASK_VOLUME;
#if 0
			mix_setparentchild(m, SOUND_MIXER_VOLUME, SOUND_MASK_PCM);
			mix_setrealdev(m, SOUND_MIXER_VOLUME, SOUND_MIXER_NONE);
#else
//			logMsg("XXX mix_setparentchild SOUND_MIXER_VOLUME SOUND_MASK_PCM\n");
//			logMsg("XXX mix_setrealdev SOUND_MIXER_VOLUME SOUND_MIXER_NONE\n");
#endif
//			logMsg("Forcing master volume with PCM\n");
		}
	}

	recmask &= (1 << SOUND_MIXER_NRDEVICES) - 1;
	mask &= (1 << SOUND_MIXER_NRDEVICES) - 1;

	pcmDevice->recDevMask = recmask;
	pcmDevice->devMask = mask;

	return 0;
}

int VoodooHDADevice::audioCtlOssMixerSet(PcmDevice *pcmDevice, UInt32 dev, UInt32 left, UInt32 right)
{
	FunctionGroup *funcGroup = pcmDevice->funcGroup;
	AudioControl *control;
	UInt32 mask = 0;

	/* WTLAudio: dev comes from the user client (0-255); left/right have SOUND_MIXER_NRDEVICES slots */
	if (dev >= SOUND_MIXER_NRDEVICES)
		return -1;
	
	LOCK();
	
	//logMsg("VoodooHDADevice[%p]::audioCtlOssMixerSet(%p, %ld, %ld, %ld)\n", this, pcmDevice, dev, left, right);

	// Save new values. 
	pcmDevice->left[dev] = left;
	pcmDevice->right[dev] = right;

	
	// 'ogain' is the special case implemented with EAPD.
	if (dev == SOUND_MIXER_OGAIN) {
		Widget *widget = NULL;
		int i;
		UInt32 orig;
	
		for (i = funcGroup->startNode; i < funcGroup->endNode; i++) {
			widget = widgetGet(funcGroup, i);
			if (!widget || (widget->enable == 0))
				continue;
			if ((widget->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX) ||
			    	(widget->params.eapdBtl == HDAC_INVALID))
				continue;
			break;
		}
		
		if (i >= funcGroup->endNode) {
			UNLOCK();
			return -1;
		}
		orig = widget->params.eapdBtl;
		if (left == 0)
			widget->params.eapdBtl &= ~HDA_CMD_SET_EAPD_BTL_ENABLE_EAPD;
		else
			widget->params.eapdBtl |= HDA_CMD_SET_EAPD_BTL_ENABLE_EAPD;
		if (orig != widget->params.eapdBtl) {
			UInt32 val = widget->params.eapdBtl;
			if (funcGroup->audio.quirks & HDA_QUIRK_EAPDINV)
				val ^= HDA_CMD_SET_EAPD_BTL_ENABLE_EAPD;
			sendCommand(HDA_CMD_SET_EAPD_BTL_ENABLE(funcGroup->codec->cad, widget->nid, val),
					funcGroup->codec->cad);
		}
		UNLOCK();
		return (left | (left << 8));
	}
	//Slice
	mask = (1 << dev);
/*	if(dev == SOUND_MIXER_MIC)
		mask |= SOUND_MASK_MONITOR;*/
	// Recalculate all controls related to this OSS device.
	for (int i = 0; (control = audioCtlEach(funcGroup, i)); i++) {
		UInt32 mute;
		int lvol, rvol;
		if ((control->enable == 0) || !(control->ossmask & mask))
			continue;
		if (!(((pcmDevice->playChanId >= 0) &&
				(control->widget->bindAssoc == mChannels[pcmDevice->playChanId].assocNum)) ||
		    	((pcmDevice->recChanId >= 0) &&
				(control->widget->bindAssoc == mChannels[pcmDevice->recChanId].assocNum)) ||
		    	(control->widget->bindAssoc == -2)))
			continue;

		lvol = 100;
		rvol = 100;
		for (int j = 0; j < SOUND_MIXER_NRDEVICES; j++) {
			if (control->ossmask & (1 << j)) {
				lvol = lvol * pcmDevice->left[j] / 100;
				rvol = rvol * pcmDevice->right[j] / 100;
			}
		}
		mute = (lvol == 0) ? HDA_AMP_MUTE_LEFT : 0;
		mute |= (rvol == 0) ? HDA_AMP_MUTE_RIGHT : 0;

        // VertexBZ: Separated flags for Volume/PCM and Mic Half Volume fixes
		if ((dev == SOUND_MIXER_VOLUME && mEnableHalfVolumeFix) ||
            (dev == SOUND_MIXER_PCM && mEnableVolumeChangeFix) ||
            (dev == SOUND_MIXER_MIC && mEnableHalfMicVolumeFix)) {
			// cue8chalk: lerp the volume between the midpoint and the end to get the true value
			lvol = ilerp(control->offset >> 1, control->offset, ((lvol * control->step + 50) / 100) / (control->offset != 0 ? (float)control->offset : 1));
			rvol = ilerp(control->offset >> 1, control->offset, ((rvol * control->step + 50) / 100) / (control->offset != 0 ? (float)control->offset : 1));
		} else {
			lvol = (lvol * control->step + 50) / 100;
			rvol = (rvol * control->step + 50) / 100;
		}
        
		audioCtlAmpSet(control, mute, lvol, rvol);
	}

	UNLOCK();

	return (left | (right << 8));
}

int VoodooHDADevice::ilerp(int a, int b, float t) {
	return a + (t * (float)(b - a));
}

UInt32 VoodooHDADevice::audioCtlOssMixerSetRecSrc(PcmDevice *pcmDevice, UInt32 src)
{
	FunctionGroup *funcGroup = pcmDevice->funcGroup;
	Channel *channel;
	UInt32 ret = 0xffffffff;

//		logMsg("VoodooHDADevice[%p]::audioCtlOssMixerSetRecSrc(%p, 0x%lx)\n", this, pcmDevice, src);

	if (pcmDevice->recChanId < 0 || pcmDevice->recChanId >= mNumChannels)
		return 0;

	LOCK();

	/* Commutate requested recsrc for each ADC. */
	channel = &mChannels[pcmDevice->recChanId];
	for (int i = 0; channel->io[i] != -1; i++) {
		Widget *widget = widgetGet(funcGroup, channel->io[i]);
		if (!widget || (widget->enable == 0))
			continue;
		ret &= audioCtlRecSelComm(pcmDevice, src, channel->io[i], 0);
	}

	UNLOCK();

	return ((ret == 0xffffffff) ? 0 : ret);
}
//never used
int VoodooHDADevice::audioCtlOssMixerGet(PcmDevice *pcmDevice, UInt32 dev, UInt32* left, UInt32* right)
{
	FunctionGroup *funcGroup = pcmDevice->funcGroup;
	AudioControl *control;
	int lvol = 100, rvol = 100;
//	bool bFound = false;
//	int controlIndex;
	//Slice
	UInt32 mask = (1 << dev);
 
	LOCK();
	
	/* Recalculate all controls related to this OSS device. */
	for (int i = 0; (control = audioCtlEach(funcGroup, i)); i++) {
		if ((control->enable == 0) || !(control->ossmask & mask))
			continue;
		if (!(((pcmDevice->playChanId >= 0) &&
			   (control->widget->bindAssoc == mChannels[pcmDevice->playChanId].assocNum)) ||
			  ((pcmDevice->recChanId >= 0) &&
			   (control->widget->bindAssoc == mChannels[pcmDevice->recChanId].assocNum)) ||
			  (control->widget->bindAssoc == -2)))
			continue;
	
		audioCtlAmpGetGain(control);
	
		if(control->step != 0) {
			lvol = 100 * control->left / control->step;
			rvol = 100 * control->right / control->step;
			
			pcmDevice->left[dev] = lvol;
			pcmDevice->right[dev] = rvol;
		}
	}
	
	UNLOCK();
	
	if(left != 0) (*left) = lvol;
	if(right != 0) (*right) = rvol;
	
	return (lvol | (rvol << 8));
}

void VoodooHDADevice::mixerSetDefaults(PcmDevice *pcmDevice)
{
	//IOLog("VoodooHDADevice::mixerSetDefaults\n");
	for (int n = 0; n < SOUND_MIXER_NRDEVICES; n++) {
		uint32_t def = mMixerDefaults[n];
		if (def > 100)
			def = 100;
		audioCtlOssMixerSet(pcmDevice, n, def, def);
	}
//Slice - attention!	
//	if (audioCtlOssMixerSetRecSrc(pcmDevice, SOUND_MASK_INPUT) == 0)
		//errorMsg("warning: couldn't set recording source to input\n");
		return;
}

void VoodooHDADevice::mixerResume(PcmDevice *pcmDevice)
{
	for (int n = 0; n < SOUND_MIXER_NRDEVICES; n++)
		audioCtlOssMixerSet(pcmDevice, n, pcmDevice->left[n], pcmDevice->right[n]);
	audioCtlOssMixerSetRecSrc(pcmDevice, SOUND_MASK_INPUT);	// ignore error
}

/*******************************************************************************************/
/*******************************************************************************************/

Channel *VoodooHDADevice::channelInit(PcmDevice *pcmDevice, int direction)
{
	FunctionGroup *funcGroup = pcmDevice->funcGroup;
	Channel *channel;
	int ord = 0, chid;

	chid = (direction == PCMDIR_PLAY) ? pcmDevice->playChanId : pcmDevice->recChanId;
	channel = &mChannels[chid];
	for (int i = 0; i < mNumChannels && i < chid; i++)
		if (channel->direction == mChannels[i].direction)
			ord++;
	if (mLateProbing && ord >= ((direction == PCMDIR_PLAY) ? mOutStreamsSup : mInStreamsSup)) {
		/* hdmi-audio: late codec, no free stream descriptor of this direction */
		errorMsg("VoodooHDA HDMI: late channel %d: no free %s stream (ord %d)\n", chid,
				(direction == PCMDIR_PLAY) ? "output" : "input", ord);
		channel->numBlocks = 0;
		return NULL;
	}
	if (direction == PCMDIR_PLAY)
		channel->off = (mInStreamsSup + ord) << 5;
	else
		channel->off = ord << 5;

	if (funcGroup->audio.quirks & HDA_QUIRK_FIXEDRATE) {
		channel->caps.minSpeed = channel->caps.maxSpeed = 48000;
		channel->pcmRates[0] = 48000;
		channel->pcmRates[1] = 0;
	}
	if (mDmaPosMem)
		channel->dmaPos = (UInt32 *) (mDmaPosMem->virtAddr + (mStreamCount * 8));
	else
		channel->dmaPos = NULL;
	channel->streamId = ++mStreamCount;
	channel->direction = direction;
	channel->blockSize = pcmDevice->chanSize / pcmDevice->chanNumBlocks;
	channel->numBlocks = pcmDevice->chanNumBlocks;

	if (bdlAlloc(channel) != 0) {
		channel->numBlocks = 0;
		return NULL;
	}

  channel->buffer = allocateDmaMemory(pcmDevice->chanSize, "buffer",
                                      mInhibitCache ? kIOMapInhibitCache : kIOMapDefaultCache);
	if (!channel->buffer) {
		errorMsg("can't allocate sound buffer!\n");
		return NULL;
	}
	ASSERT(channel->buffer->size == pcmDevice->chanSize);

	ASSERT(channel->blockSize <= (pcmDevice->chanSize / HDA_BDL_MIN));
	ASSERT(channel->blockSize >= HDA_BLK_MIN);
	ASSERT(channel->numBlocks <= HDA_BDL_MAX);
	ASSERT(channel->numBlocks >= HDA_BDL_MIN);

	return channel;
}

int VoodooHDADevice::channelSetFormat(Channel *channel, UInt32 format)
{
  // 🔧 Разрешаем 32-бит для цифровых потоков (HDMI/DP), даже если кодек не объявил его в caps
  if (channel->pcmDevice && channel->pcmDevice->digital >= 2) {
    if (format & AFMT_S32_LE) {
      channel->format = format;
      return 0;
    }
  }
  
	for (int i = 0; channel->caps.formats[i] != 0; i++) {
		if (format == channel->caps.formats[i]) {
			channel->format = format;
			return 0;
		}
	}

	return -1;
}

int VoodooHDADevice::channelSetSpeed(Channel *channel, UInt32 reqSpeed)
{
	UInt32 speed = 0;

	for (int i = 0; channel->pcmRates[i] != 0; i++) {
		UInt32 threshold;
		speed = channel->pcmRates[i];
		threshold = speed + ((channel->pcmRates[i + 1] != 0) ? ((channel->pcmRates[i + 1] - speed) >> 1) : 0);
		if (reqSpeed < threshold)
			break;
	}

	if (speed == 0) /* impossible */
		channel->speed = 48000;
	else
		channel->speed = speed;

	return channel->speed;
}

void VoodooHDADevice::channelStop(Channel *channel, const bool shouldLock)
{
	FunctionGroup *funcGroup = channel->funcGroup;
	nid_t cad = funcGroup->codec->cad;

	if (shouldLock)
		LOCK();

	if (channel->pcmDevice && channel->pcmDevice->digital >= 2) {
		nid_t pin = getHDMIPinForChannel(channel);
    logMsg("VoodooHDA DBG: channelStop HDMI pin=%d streamId=%d\n",
		      pin, channel->streamId);
		if (pin != (nid_t)-1 && mFBNotifier)
			mFBNotifier->notifyStreamingState(cad, pin, false);
	}

	streamStop(channel);

	for (int i = 0; channel->io[i] != -1; i++) {
		Widget *widget = widgetGet(channel->funcGroup, channel->io[i]);
		if (!widget)
			continue;
		if (HDA_PARAM_AUDIO_WIDGET_CAP_DIGITAL(widget->params.widgetCap))
			sendCommand(HDA_CMD_SET_DIGITAL_CONV_FMT1(cad, channel->io[i], 0), cad);
		sendCommand(HDA_CMD_SET_CONV_STREAM_CHAN(cad, channel->io[i], 0), cad);
	}

	pmStreamEndLocked(channel, false);

	if (shouldLock)
		UNLOCK();
}
#if 0
void VoodooHDADevice::channelStart(Channel *channel, const bool shouldLock)
{
	if (shouldLock)
		LOCK();

	if (channel->pcmDevice && channel->pcmDevice->digital >= 2) {
		nid_t pin = getHDMIPinForChannel(channel);
    logMsg("VoodooHDA DBG: channelStart HDMI pin=%d streamId=%d speed=%d\n",
		      pin, channel->streamId, (int)channel->speed);
	}
  bool isDigital = (channel->funcGroup->audio.assocs[channel->assocNum].digital != 0);
  
	streamStop(channel);
	streamReset(channel);
  // Для аналога оставляем ожидание
  int timeout = 200;
  while (timeout-- > 0) {
    if (readData32(channel->off + HDAC_SDLPIB) == 0) break;
    IODelay(10);
  }
  // 🔧 КРИТИЧНО: полная очистка статусных флагов ПЕРЕД настройкой DMA.
  // Убирает "хвосты" BCIS/FIFOE от предыдущего потока (HDMI или аналог).
  writeData8(channel->off + HDAC_SDSTS, 0xFF); // 0xFF = сброс всех битов SDSTS
  
	bdlSetup(channel);
	streamSetId(channel);
	streamSetup(channel);
  
  if (isDigital) {
    IODelay(5000); // 5 мс
  }
  
	streamStart(channel);

	if (channel->pcmDevice && channel->pcmDevice->digital >= 2 && mFBNotifier) {
		nid_t pin = getHDMIPinForChannel(channel);
		if (pin != (nid_t)-1)
			mFBNotifier->notifyStreamingState(channel->funcGroup->codec->cad, pin, true);
	}

	if (shouldLock)
		UNLOCK();
}
#else
void VoodooHDADevice::channelStart(Channel *channel, const bool shouldLock)
{
  if (shouldLock)
    LOCK();
  bool pmHeld = pmStreamBeginLocked(channel);	/* vhda-pm: codec to D0 + restore before the stream */
  if (mLateProbeMode && channel >= mChannels && channel < mChannels + 64)
    mChanStarts[channel - mChannels]++;	/* x3j diag */
  
  if (channel->pcmDevice && channel->pcmDevice->digital >= 2) {
    nid_t pin = getHDMIPinForChannel(channel);
    IOLog("VoodooHDA DBG: channelStart HDMI pin=%d streamId=%d speed=%d\n",
          pin, channel->streamId, (int)channel->speed);
  }
  
  streamStop(channel);
  streamReset(channel);
  bdlSetup(channel);
  streamSetId(channel);
  streamSetup(channel);
  streamStart(channel);
  pmStreamEndLocked(channel, pmHeld);
  
  if (channel->pcmDevice && channel->pcmDevice->digital >= 2 && mFBNotifier) {
    nid_t pin = getHDMIPinForChannel(channel);
    if (pin != (nid_t)-1)
      mFBNotifier->notifyStreamingState(channel->funcGroup->codec->cad, pin, true);
  }
  
  if (shouldLock)
    UNLOCK();
}

#endif

int VoodooHDADevice::channelGetPosition(Channel *channel)
{
	UInt32 position;

	LOCK();

	if (channel->dmaPos)
		position = *(channel->dmaPos);
	else
		position = readData32(channel->off + HDAC_SDLPIB);

	UNLOCK();

	/* Round to available space and force 128 bytes aligment. */
	position %= (channel->blockSize * channel->numBlocks - channel->slack);
#if 0
	/* Since mSampleSize may be non-power of 2 */
	position &= HDA_BLK_ALIGN;
#endif

	return position;
}

static
UInt8 calculateStripectl(UInt8 globalSDO, UInt8 stripecap, UInt16 format)
{
#define EXTRACT_CHAN(fmt) (fmt & 15)
#define EXTRACT_BITS(fmt) ((fmt >> 4) & 7)
#define EXTRACT_MULT(fmt) ((fmt >> 11) & 7)
	switch (globalSDO) {
		case 2:
			/* Controller supports 4-stripe */
			if (stripecap & 4) {
				/* Codec audio output widget supports 4-stripe */
				/* Need at least 32-bit per sample frame for 4-stripe */
				if (EXTRACT_BITS(format) == 4)
					return 2;	/* Have 32-bit samples, allow 4-stripe */
				if (EXTRACT_BITS(format)) {
					/* Using 16 to 24-bit samples, check if CHAN > 1 or MULT > 1 */
					if (EXTRACT_CHAN(format))
						return 2;	/* CHAN > 1 */
					if (EXTRACT_MULT(format))
						return 2;	/* MULT > 1 */
				}
				/* Using 8-bit samples, check if CHAN * MULT >= 4 */
				if ((EXTRACT_CHAN(format) + 1) * (EXTRACT_MULT(format) + 1) >= 4)
					return 2;
				/* else can't do 4-stripe */
			} /* else can't do 4-stripe */
			/* fall through and try 2-stripe */
		case 1:
			/* Controller supports 2-stripe */
			if (stripecap & 2) {
				/* Codec audio output widget supports 2-stripe */
				/* Need at least 16-bit per sample frame for 2-stripe */
				if (EXTRACT_BITS(format))
					return 1;	/* Have at least 16-bit samples, allow 2-stripe */
				/* Using 8-bit samples, check if CHAN > 1 or MULT > 1 */
				if (EXTRACT_CHAN(format))
					return 1;	/* CHAN > 1 */
				if (EXTRACT_MULT(format))
					return 1;	/* MULT > 1 */
				/* else can't do 2-stripe */
			} /* else can't do 2-stripe */
			break; /* revert to no-stripe */
	} /* default: controller does not support striping */
	return 0;
#undef EXTRACT_MULT
#undef EXTRACT_BITS
#undef EXTRACT_CHAN
}

/*******************************************************************************************/
/*******************************************************************************************/

/*
 * Intel display codecs do not deliver tagged unsolicited responses when a
 * display comes up, and the display is usually brought up after the codec
 * probe, so HDMI engines stay deferred. Called from the timer with mLock
 * held: activate the Intel HDMI engines whose pin now reports presence.
 */
void VoodooHDADevice::intelHdmiPollPresence()
{
	for (int i = 0; i < mNumHDMIEngines && i < 16; i++) {
		HDMIEngineSlot *slot = &mHDMIEngines[i];
		if (slot->activated || slot->cad < 0 || slot->cad >= HDAC_CODEC_MAX || !mCodecs[slot->cad] ||
				!mCodecs[slot->cad]->intelVendorNid)
			continue;
		UInt32 sense = intelHdmiSensePin(slot->cad, slot->pinNid);
		if (mLateProbeMode ? !intelSinkPresent(sense) : (sense == HDAC_INVALID || !(sense & (1U << 31))))
			continue;
		/* Same steps as updateHDMIEnginePresence() uses to activate one engine */
		(void) setHDMIEngineDisplayName(NULL, slot, false);
		Widget *widget = slot->channel ? widgetGet(slot->channel->funcGroup, slot->pinNid) : NULL;
		if (widget)
			slot->engine->mPortType = HDA_PARAM_PIN_CAP_DP(widget->pin.cap) ?
					kIOAudioDeviceTransportTypeDisplayPort : kIOAudioDeviceTransportTypeHdmi;
		if (mLateProbeMode && widget)
			intelHdmiNameEngine(slot, widget);	/* x3b: ELD monitor name + HDMI/DP, unique per pin */
		IOReturn aret = activateAudioEngine(slot->engine);
		if (mLateProbeMode)
			mSlotActRet[i] = aret;
		if (aret == kIOReturnSuccess)
			slot->activated = true;
	}
	if (mLateProbeMode)
		intelUnshareAll();	/* x3i: idle pins must not sit on an active output's converter, before any stream */
	/* kext-audit x3k-a2: the ioreg diag readout (~150 verbs) once a minute instead of every tick; always during
	 * the late-probe window and on the first tick after start/wake */
	if (mLateProbeMode && (!mSleepFix || mLateProbeTicks > 0 || (mPollTick % 6) == 0))
		intelHdmiPublishState();
}

/*
 * hdmi-audio x3b (vhda-lateprobe only): name an Intel HDMI/DP engine from the ELD of the device entry
 * intelHdmiSensePin() selected (monitor name at ELD byte 20, length in byte 4 bits 4:0; connection type in
 * byte 5 bits 3:2, 0 = HDMI, 1 = DP).  Without a usable name: "HDMI/DP Audio (pin N)", so two displays never share
 * a name.  Caller holds mLock; the engine is not active yet.
 */
void VoodooHDADevice::intelHdmiNameEngine(HDMIEngineSlot *slot, Widget *widget)
{
	char name[48];
	int mnl = 0;
	bool dp = false;

	hdaa_eld_handler(widget);	/* reads the ELD with GET_HDMI_ELDD when the pin reports ELD valid */
	if (widget->eld && widget->eld_len >= 20) {
		mnl = widget->eld[4] & 0x1f;
		dp = ((widget->eld[5] >> 2) & 3) == 1;
		if (20 + mnl > widget->eld_len)
			mnl = widget->eld_len - 20;
	}
	int n = 0;
	for (int i = 0; i < mnl && n < (int)sizeof(name) - 1; i++) {
		char c = (char)widget->eld[20 + i];
		if (c >= 0x20 && c < 0x7f)
			name[n++] = c;
	}
	while (n > 0 && name[n - 1] == ' ')
		n--;
	name[n] = 0;
	if (n > 0)
		snprintf(slot->engine->mPortNameBuf, sizeof(slot->engine->mPortNameBuf), "%s (%s)", name,
				dp ? "DisplayPort" : "HDMI");
	else
		snprintf(slot->engine->mPortNameBuf, sizeof(slot->engine->mPortNameBuf), "HDMI/DP Audio (pin %d)",
				(int)slot->pinNid);
	slot->engine->mPortName = slot->engine->mPortNameBuf;
	if (widget->eld && widget->eld_len >= 20)
		slot->engine->mPortType = dp ? kIOAudioDeviceTransportTypeDisplayPort : kIOAudioDeviceTransportTypeHdmi;
}

/*
 * hdmi-audio x3b (vhda-lateprobe only): this kext's IOLog/printf lines are not in the unified log on this machine
 * (OpenCore-injected kext), so the state goes into the IORegistry instead:
 *   ioreg -rw0 -c VoodooHDADevice -k VoodooHDA-HDMI
 * One entry per HDMI engine slot: pin, device entry selected, pin sense, active, name; plus the late-probe counters.
 * Caller holds mLock.  Slots that are not active also get the pin sense of entries 0..3 (no stream runs on them).
 */
void VoodooHDADevice::intelHdmiPublishState()
{
	static char buf[2048];	/* mLock held: one caller at a time */
	int len = snprintf(buf, sizeof(buf), "OSS %d ISS %d channels %d late-skipped %d HDMI-slots %d sinkmask 0x%04x "
			"defer %d unshare %d scan[%s ] |", mOutStreamsSup, mInStreamsSup, mNumChannels, mLateSkipped,
			mNumHDMIEngines, (unsigned)mIntelSinkMask, mIntelDefer, mUnshareMoved, mIntelSinkText);
	for (int i = 0; i < mNumHDMIEngines && i < 16 && len < (int)sizeof(buf) - 260; i++) {
		HDMIEngineSlot *slot = &mHDMIEngines[i];
		if (slot->cad < 0 || slot->cad >= HDAC_CODEC_MAX || !mCodecs[slot->cad])
			continue;
		nid_t cad = slot->cad, pin = slot->pinNid;
		UInt32 cur = sendCommand(HDA_CMD_12BIT(cad, pin, 0xf35, 0), cad);
		UInt32 sense = sendCommand(HDA_CMD_GET_PIN_SENSE(cad, pin), cad);
		len += snprintf(buf + len, sizeof(buf) - len, " cad%d pin%d dev%u sense %08x %s ret %x '%s'", (int)cad, (int)pin,
				(unsigned)(cur & 0x3f), (unsigned)sense, slot->activated ? "ACTIVE" : "idle", (unsigned)mSlotActRet[i],
				(slot->engine && slot->engine->mPortName) ? slot->engine->mPortName : "-");
		if (slot->activated && slot->channel && mCodecs[cad]->intelVendorNid) {
			/* x3h: what the hardware is set to (read during playback): pin conn select, pin ctl, out amp L/R,
			 * converter nid, its stream/channel, format, digital control (DIGEN bit 0), channel count, # of other
			 * pins/entries on our converter */
			nid_t cvt = slot->channel->io[0];
			UInt32 sel = sendCommand(HDA_CMD_12BIT(cad, pin, 0xf01, 0), cad);
			UInt32 pctl = sendCommand(HDA_CMD_12BIT(cad, pin, 0xf07, 0), cad);
			UInt32 ampl = sendCommand(HDA_CMD_4BIT(cad, pin, 0xb, 0xa000), cad);
			UInt32 ampr = sendCommand(HDA_CMD_4BIT(cad, pin, 0xb, 0x8000), cad);
			UInt32 sc = sendCommand(HDA_CMD_12BIT(cad, cvt, 0xf06, 0), cad);
			UInt32 fmt = sendCommand(HDA_CMD_4BIT(cad, cvt, 0xa, 0), cad);
			UInt32 dig = sendCommand(HDA_CMD_12BIT(cad, cvt, 0xf0d, 0), cad);
			UInt32 cc = sendCommand(HDA_CMD_12BIT(cad, cvt, 0xf2d, 0), cad);
			Widget *pw = widgetGet(slot->channel->funcGroup, pin);
			int shared = 0;
			for (nid_t o = 4; o <= 15; o++) {
				if (o == pin)
					continue;
				UInt32 os = sendCommand(HDA_CMD_12BIT(cad, o, 0xf01, 0), cad);
				UInt32 oc = sendCommand(HDA_CMD_12BIT(cad, o, 0xf07, 0), cad);
				if (os != HDAC_INVALID && (os & 0xff) == (sel & 0xff) && oc != HDAC_INVALID && (oc & 0x40))
					shared++;	/* x3k: only pins that output */
			}
			len += snprintf(buf + len, sizeof(buf) - len, " {sel %x ctl %x amp %x/%x cvt %d sc %x fmt %x dig %x cc %x "
					"shared %d sid %d run %d starts %d conn[%d %d %d %d]}", (unsigned)sel, (unsigned)pctl, (unsigned)ampl,
					(unsigned)ampr, (int)cvt, (unsigned)sc, (unsigned)fmt, (unsigned)dig, (unsigned)cc, shared,
					(int)slot->channel->streamId, (slot->channel->flags & HDAC_CHN_RUNNING) ? 1 : 0,
					(slot->channel >= mChannels && slot->channel < mChannels + 64) ? mChanStarts[slot->channel - mChannels] : -1,
					pw ? (int)pw->conns[0] : -1, pw ? (int)pw->conns[1] : -1, pw ? (int)pw->conns[2] : -1,
					pw ? (int)pw->conns[3] : -1);
		}
		if (!slot->activated && cur != HDAC_INVALID && mCodecs[cad]->intelVendorNid) {
			len += snprintf(buf + len, sizeof(buf) - len, " [");
			for (UInt32 dev = 0; dev < 4; dev++) {
				sendCommand(HDA_CMD_12BIT(cad, pin, 0x735, dev), cad);
				UInt32 s = sendCommand(HDA_CMD_GET_PIN_SENSE(cad, pin), cad);
				len += snprintf(buf + len, sizeof(buf) - len, "%s%08x", dev ? " " : "", (unsigned)s);
			}
			sendCommand(HDA_CMD_12BIT(cad, pin, 0x735, cur & 0x3f), cad);
			len += snprintf(buf + len, sizeof(buf) - len, "]");
		}
		len += snprintf(buf + len, sizeof(buf) - len, ";");
	}
	setProperty("VoodooHDA-HDMI", buf);
}

/*
 * The Intel display codec is reset when the display is brought up, after
 * the probe, and its widgets are left in D3. Before each stream, put the
 * converter and pin in D0.
 */
void VoodooHDADevice::intelHdmiPrepareStream(Channel *channel)
{
	Codec *codec = channel->funcGroup->codec;
	nid_t cad = codec->cad;
	nid_t pin = getHDMIPinForChannel(channel);

	if (!codec->intelVendorNid)
		return;

	for (int i = 0; channel->io[i] != -1; i++)
		sendCommand(HDA_CMD_SET_POWER_STATE(cad, channel->io[i], HDA_CMD_POWER_STATE_D0), cad);
	if (pin != (nid_t)-1)
		sendCommand(HDA_CMD_SET_POWER_STATE(cad, pin, HDA_CMD_POWER_STATE_D0), cad);
	if (mLateProbeMode && pin != (nid_t)-1) {
		/* hdmi-audio x3: select the device entry that carries the sink (it resets to 0 after a wake), then
		 * re-apply the pin's converter selection, which is per device entry */
		Widget *w = widgetGet(channel->funcGroup, pin);
		(void) intelHdmiSensePin(cad, pin);
		if (w && w->selconn >= 0) {
			sendCommand(HDA_CMD_SET_CONNECTION_SELECT_CONTROL(cad, pin, w->selconn), cad);
			intelUnshareConverter(channel, pin, w->selconn);
		}
	}
}

/*
 * hdmi-audio x3h (vhda-lateprobe only): Linux intel_not_share_assigned_cvt().  On Haswell+ Intel display codecs a
 * converter must feed only one pin/device entry; every pin's connection select (and every device entry of it) defaults
 * to index 0, so a stream on the converter at index 0 is shared with all the idle pins and the sink gets no audio.
 * Before a stream: every other pin / device entry that selects our converter index is moved to a converter no active
 * HDMI engine uses.  Caller holds mLock.  mUnshareMoved counts the moves (ioreg VoodooHDA-HDMI).
 */
/* x3i: unshare every active Intel HDMI/DP pin's converter (mLock held); cheap when nothing selects it */
void VoodooHDADevice::intelUnshareAll()
{
	for (int i = 0; i < mNumHDMIEngines && i < 16; i++) {
		HDMIEngineSlot *slot = &mHDMIEngines[i];
		if (!slot->activated || !slot->channel || slot->cad < 0 || slot->cad >= HDAC_CODEC_MAX ||
				!mCodecs[slot->cad] || !mCodecs[slot->cad]->intelVendorNid)
			continue;
		Widget *w = widgetGet(slot->channel->funcGroup, slot->pinNid);
		if (w && w->selconn >= 0)
			intelUnshareConverter(slot->channel, slot->pinNid, w->selconn);
	}
}

void VoodooHDADevice::intelUnshareConverter(Channel *channel, nid_t pin, int ourIdx)
{
	nid_t cad = channel->funcGroup->codec->cad;
	UInt32 used = 1U << ourIdx;
	nid_t activePins[16];
	int activeIdx[16], na = 0;

	for (int i = 0; i < mNumHDMIEngines && i < 16; i++) {
		HDMIEngineSlot *slot = &mHDMIEngines[i];
		if (slot->cad != cad || !slot->channel)
			continue;
		Widget *sw = widgetGet(slot->channel->funcGroup, slot->pinNid);
		if (sw && sw->selconn >= 0 && sw->selconn < 32) {
			used |= 1U << sw->selconn;
			activePins[na] = slot->pinNid;
			activeIdx[na++] = sw->selconn;
		}
	}
	Widget *w = widgetGet(channel->funcGroup, pin);
	int nconns = (w && w->nconns > 0) ? w->nconns : 4;
	int freeIdx = -1;
	for (int k = nconns - 1; k >= 0; k--)
		if (!(used & (1U << k))) { freeIdx = k; break; }
	if (freeIdx < 0)
		return;
	/*
	 * x3j: the connection select is per PIN here, not per device entry: device entries only get their own state in
	 * DP1.2/MST mode (vendor verb 0x781 bit 1, Linux intel_haswell_fixup_enable_dp12), which is off.  x3h/x3i walked
	 * entries 1..3 of the active pins too and so moved the live pins themselves onto the spare converter (both read
	 * "sel 3", the stream ran on another converter: silence, and the counter churned every poll).  Only idle pins are
	 * moved now, and an active pin is put back on its own converter if anything moved it.
	 */
	for (nid_t nid = 4; nid <= 15; nid++) {
		int own = -1;
		for (int a = 0; a < na; a++)
			if (activePins[a] == nid)
				own = activeIdx[a];
		UInt32 sel = sendCommand(HDA_CMD_12BIT(cad, nid, 0xf01, 0), cad);
		if (sel == HDAC_INVALID)
			continue;
		UInt32 octl = sendCommand(HDA_CMD_12BIT(cad, nid, 0xf07, 0), cad);
		if (own < 0 && (octl == HDAC_INVALID || !(octl & 0x40)))
			continue;	/* x3k: a pin with its output off carries nothing; its select does not stick anyway */
		if (own >= 0) {
			if ((int)(sel & 0xff) != own) {
				sendCommand(HDA_CMD_12BIT(cad, nid, 0x701, own), cad);
				mUnshareMoved += 1000;	/* an active pin had to be put back */
			}
			continue;
		}
		if ((int)(sel & 0xff) == ourIdx) {
			sendCommand(HDA_CMD_12BIT(cad, nid, 0x701, freeIdx), cad);
			mUnshareMoved++;
		}
	}
}

/*
 * hdmi-audio x3 (only with vhda-lateprobe): Intel display codec pins (ADL-P/MTL/ARL: 4 device entries per pin, one
 * per transcoder, Linux patch_i915_tgl_hdmi dev_num 4) report the sink on the device entry the display engine feeds,
 * which need not be entry 0.  Reads the pin sense; if entry 0 shows nothing, tries entries 0..3 (Device Select verb
 * 0x735 / 0xF35) and leaves the one with presence selected, so ELD reads, converter selection and the infoframe go
 * to it.  Returns that entry's pin sense, or the first sense when none shows presence (selection restored).
 * Caller holds mLock.
 */
UInt32 VoodooHDADevice::intelHdmiSensePin(nid_t cad, nid_t pin)
{
	UInt32 sense = sendCommand(HDA_CMD_GET_PIN_SENSE(cad, pin), cad);
	if (!mLateProbeMode || sense == HDAC_INVALID || intelSinkPresent(sense))
		return sense;
	UInt32 cur = sendCommand(HDA_CMD_12BIT(cad, pin, 0xf35, 0), cad);
	if (cur == HDAC_INVALID)
		return sense;
	for (UInt32 dev = 0; dev < 4; dev++) {
		sendCommand(HDA_CMD_12BIT(cad, pin, 0x735, dev), cad);
		UInt32 s = sendCommand(HDA_CMD_GET_PIN_SENSE(cad, pin), cad);
		if (intelSinkPresent(s)) {
			if (dev != (cur & 0x3f))
				IOLog("VoodooHDA HDMI: codec #%d pin %d: sink on device entry %u (was %u), sense 0x%08x\n",
						(int)cad, (int)pin, (unsigned)dev, (unsigned)(cur & 0x3f), (unsigned)s);
			return s;
		}
	}
	sendCommand(HDA_CMD_12BIT(cad, pin, 0x735, cur & 0x3f), cad);
	return sense;
}

/*
 * hdmi-audio x3d (vhda-lateprobe only): the analog codec's external jack microphone pin (Mic In, Jack connectivity,
 * presence detect capable) of an input channel, or -1.  On this machine: ALC236 nid 25 0x03a1e040 "Microphone (White
 * Left)", the headset (combo) jack mic; the internal DMIC is on the DSP (ArlDmic), not on this codec.
 */
nid_t VoodooHDADevice::headsetMicPin(Channel *channel)
{
	if (!channel || !channel->funcGroup || !channel->funcGroup->codec || channel->assocNum < 0 ||
			channel->direction != PCMDIR_REC || channel->funcGroup->codec->vendorId == INTEL_VENDORID)
		return (nid_t)-1;
	AudioAssoc *assoc = &channel->funcGroup->audio.assocs[channel->assocNum];
	for (int j = 0; j < 16; j++) {
		if (assoc->pins[j] <= 0)
			continue;
		Widget *w = widgetGet(channel->funcGroup, assoc->pins[j]);
		if (!w || w->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX)
			continue;
		UInt32 conf = w->pin.config;
		if (HDA_CONFIG_DEFAULTCONF_DEVICE(conf) == 10 && HDA_CONFIG_DEFAULTCONF_CONNECTIVITY(conf) == 0 &&
				HDA_PARAM_PIN_CAP_PRESENCE_DETECT_CAP(w->pin.cap))
			return assoc->pins[j];
	}
	return (nid_t)-1;
}

/* x3d: called from the timer, mLock not held.  Hide/show each headset-mic input engine by jack presence. */
void VoodooHDADevice::headsetMicPoll()
{
	VoodooHDAEngine *eng[8];
	bool present[8];
	int n = 0;

	LOCK();
	if ((mSleepFix && mHwSuspended) || mPmIdle) {	/* vhda-pm: no verbs to a codec in D3 */
		UNLOCK();
		return;
	}
	for (int i = 0; i < mNumChannels && n < 8; i++) {
		nid_t pin = headsetMicPin(&mChannels[i]);
		if (pin == (nid_t)-1)
			continue;
		VoodooHDAEngine *e = lookupEngine(i);
		if (!e)
			continue;
		nid_t cad = mChannels[i].funcGroup->codec->cad;
		UInt32 sense = sendCommand(HDA_CMD_GET_PIN_SENSE(cad, pin), cad);
		eng[n] = e;
		present[n] = sense != HDAC_INVALID && (sense & (1U << 31));
		n++;
	}
	analogJackPoll();	/* x3h */
	UNLOCK();
	for (int i = 0; i < n; i++)
		eng[i]->setHeadsetHidden(!present[i], true);
}

/*
 * hdmi-audio x3h (vhda-lateprobe only), mLock held: analog codec headphone pins (HP Out, Jack): with a headphone
 * present, make sure the pin drives (pin ctl OUT 0x40 | HP 0x80) and its output amp is unmuted (gain kept).  The stock
 * jack switch only mutes the speaker / unmutes the HP through mixer controls.  The state goes to ioreg
 * "VoodooHDA-Analog": per output pin: sense, pin ctl, out amp L/R, EAPD (verb F0C).
 */
/* x3i: Realtek processing coefficients (vendor widget 0x20, or the coefex nid): Linux alc_read/write_coefex_idx */
UInt32 VoodooHDADevice::rtkCoefRead(nid_t cad, nid_t nid, UInt32 idx)
{
	sendCommand(HDA_CMD_4BIT(cad, nid, 0x5, idx & 0xffff), cad);
	return sendCommand(HDA_CMD_4BIT(cad, nid, 0xc, 0), cad);
}

void VoodooHDADevice::rtkCoefUpdate(nid_t cad, nid_t nid, UInt32 idx, UInt32 mask, UInt32 val)
{
	UInt32 v = rtkCoefRead(cad, nid, idx);
	if (v == HDAC_INVALID)
		return;
	UInt32 nv = (v & ~mask) | (val & mask);
	if (nv == (v & 0xffff))
		return;
	sendCommand(HDA_CMD_4BIT(cad, nid, 0x5, idx & 0xffff), cad);
	sendCommand(HDA_CMD_4BIT(cad, nid, 0x4, nv & 0xffff), cad);
}

/*
 * x3i: Linux alc256_init() for ALC236/ALC256 (patch_realtek.c v6.14), headphone part.  alc256_shutup() (Windows/Linux
 * at shutdown) sets coef 0x46 bits 13:12, which silences the headphone amp; macOS never clears them.  With a headphone
 * present: HP power low, pin out, unmute, HP power high; always: coef 0x46 bits 13:12 = 0, coefex 0x53/0x02 bit 15
 * pulse.  mLock held.
 */
void VoodooHDADevice::rtkHpInit(Codec *codec, nid_t hp, bool present)
{
	nid_t cad = codec->cad;
	if (present) {
		/* x3k: Linux alc_headset_mode_default() for 0x10ec0236/0256 (headphone, no mic): direct-drive HP amp
		 * settings and "HP amp under verb control" (coefex 0x57/0x05 bit 14 = 0), then alc_hp_enable_unmute() */
		rtkCoefUpdate(cad, 0x20, 0x1b, 0xffff, 0x0e4b);
		rtkCoefUpdate(cad, 0x20, 0x45, 0xffff, 0xc089);
		IOSleep(50);
		rtkCoefUpdate(cad, 0x20, 0x45, 0xffff, 0xc489);
		rtkCoefUpdate(cad, 0x57, 0x03, 0xffff, 0x0da3);
		rtkCoefUpdate(cad, 0x20, 0x49, 0xffff, 0x0049);
		rtkCoefUpdate(cad, 0x57, 0x05, 1U << 14, 0);
		rtkCoefUpdate(cad, 0x20, 0x06, 0xffff, 0x6100);
	} else {
		/* x3k: Linux alc_headset_mode_unplugged() for 0x10ec0236/0256 */
		rtkCoefUpdate(cad, 0x20, 0x1b, 0xffff, 0x0c4b);
		rtkCoefUpdate(cad, 0x20, 0x45, 0xffff, 0xd089);
		rtkCoefUpdate(cad, 0x20, 0x06, 0xffff, 0x6104);
		rtkCoefUpdate(cad, 0x57, 0x03, 0xffff, 0x09a3);
		rtkCoefUpdate(cad, 0x57, 0x05, 1U << 14, 0);
	}
	if (present) {
		IOSleep(2);
		rtkCoefUpdate(cad, 0x57, 0x04, 0x0007, 0x1);	/* low power */
		IOSleep(10);
		sendCommand(HDA_CMD_4BIT(cad, hp, 0x3, 0xb000), cad);	/* out amp unmute L+R, gain 0 (ALC HP: no gain steps) */
		IOSleep(10);
		rtkCoefUpdate(cad, 0x57, 0x04, 0x0007, 0x4);	/* high power */
	}
	rtkCoefUpdate(cad, 0x20, 0x46, 3U << 12, 0);
	rtkCoefUpdate(cad, 0x53, 0x02, 0x8000, 0x8000);	/* clear bit (Linux: set then clear) */
	rtkCoefUpdate(cad, 0x53, 0x02, 0x8000, 0);
	mRtkHpInits++;
}

/*
 * micmute-led x3m: the HP mic-mute LED hangs off the Realtek codec.  hpfnkeysd sets it from the mute state of the
 * default input device (the internal mic is the Intel DMIC, not on this codec).  Modes are the Linux patch_realtek.c
 * (sound/hda/codecs/realtek/alc269.c) ALC236 HP fixups:
 *   1 GPIO0 high = on   ALC236_FIXUP_HP_GPIO_LED (alc_fixup_hp_gpio_led(codec, action, 0x02, 0x01))
 *   2 GPIO0 low = on    ALC236_FIXUP_HP_MUTE_LED_MICMUTE_GPIO (micmute_led_polarity = 1)
 *   3 pin 0x1a VREF80   ALC236_FIXUP_HP_MUTE_LED_MICMUTE_VREF (alc236_fixup_hp_micmute_led_vref, off = Hi-Z)
 *   4 coef 0x35 [3:2]   ALC236_FIXUP_HP_MUTE_LED (alc236_fixup_hp_coef_micmute_led: on 2, off 1)
 *   5 = 4 inverted      ALC236_FIXUP_HP_MUTE_LED_MICMUTE_COEF_INV
 * The first write of a mechanism saves the register; switching modes puts it back.  mLock held.
 */
Codec *VoodooHDADevice::micLedCodec(nid_t *afg)
{
	for (int c = 0; c < HDAC_CODEC_MAX; c++) {
		Codec *codec = mCodecs[c];
		if (!codec || codec->vendorId != 0x10ec)
			continue;
		for (int f = 0; f < codec->numFuncGroups; f++)
			if (codec->funcGroups[f].nodeType == HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO) {
				*afg = codec->funcGroups[f].nid;
				return codec;
			}
	}
	return NULL;
}

bool VoodooHDADevice::micLedWrite(UInt8 mode, bool on)
{
	nid_t afg;
	Codec *codec = micLedCodec(&afg);
	if (!codec)
		return false;
	nid_t cad = codec->cad;
	if (mode == 1 || mode == 2) {
		UInt32 mask = sendCommand(HDA_CMD_12BIT(cad, afg, 0xf16, 0), cad);
		UInt32 dir = sendCommand(HDA_CMD_12BIT(cad, afg, 0xf17, 0), cad);
		UInt32 data = sendCommand(HDA_CMD_12BIT(cad, afg, 0xf15, 0), cad);
		if (mask == HDAC_INVALID || dir == HDAC_INVALID || data == HDAC_INVALID)
			return false;
		if (!mMicLedSaved[1]) {
			mMicLedOrig[1] = ((mask & 0xff) << 16) | ((dir & 0xff) << 8) | (data & 0xff);
			mMicLedSaved[1] = true;
		}
		bool high = (mode == 1) ? on : !on;
		data = high ? (data | 1U) : (data & ~1U);
		sendCommand(HDA_CMD_12BIT(cad, afg, 0x716, (mask | 1U) & 0xff), cad);	/* Linux alc_write_gpio() order */
		sendCommand(HDA_CMD_12BIT(cad, afg, 0x717, (dir | 1U) & 0xff), cad);
		sendCommand(HDA_CMD_12BIT(cad, afg, 0x715, data & 0xff), cad);
		return true;
	}
	if (mode == 3) {
		UInt32 ctl = sendCommand(HDA_CMD_12BIT(cad, 0x1a, 0xf07, 0), cad);
		if (ctl == HDAC_INVALID)
			return false;
		if (!mMicLedSaved[3]) {
			mMicLedOrig[3] = ctl & 0xff;
			mMicLedSaved[3] = true;
		}
		ctl = (ctl & 0xf8U) | (on ? 0x04U : 0x00U);	/* AC_PINCTL_VREF_80 / AC_PINCTL_VREF_HIZ */
		sendCommand(HDA_CMD_SET_PIN_WIDGET_CTRL(cad, 0x1a, ctl & 0xff), cad);
		return true;
	}
	if (mode == 4 || mode == 5) {
		UInt32 v = rtkCoefRead(cad, 0x20, 0x35);
		if (v == HDAC_INVALID)
			return false;
		if (!mMicLedSaved[4]) {
			mMicLedOrig[4] = v & 0xffff;
			mMicLedSaved[4] = true;
		}
		bool lit = (mode == 4) ? on : !on;
		rtkCoefUpdate(cad, 0x20, 0x35, 3U << 2, lit ? 2U << 2 : 1U << 2);
		return true;
	}
	return false;
}

void VoodooHDADevice::micLedRestore(UInt8 mode)
{
	nid_t afg;
	Codec *codec = micLedCodec(&afg);
	if (!codec)
		return;
	nid_t cad = codec->cad;
	if ((mode == 1 || mode == 2) && mMicLedSaved[1]) {
		UInt32 o = mMicLedOrig[1];
		sendCommand(HDA_CMD_12BIT(cad, afg, 0x715, o & 0xff), cad);
		sendCommand(HDA_CMD_12BIT(cad, afg, 0x717, (o >> 8) & 0xff), cad);
		sendCommand(HDA_CMD_12BIT(cad, afg, 0x716, (o >> 16) & 0xff), cad);
	} else if (mode == 3 && mMicLedSaved[3]) {
		sendCommand(HDA_CMD_SET_PIN_WIDGET_CTRL(cad, 0x1a, mMicLedOrig[3] & 0xff), cad);
	} else if ((mode == 4 || mode == 5) && mMicLedSaved[4]) {
		rtkCoefUpdate(cad, 0x20, 0x35, 3U << 2, mMicLedOrig[4]);
	}
}

void VoodooHDADevice::micLedReadback()
{
	nid_t afg;
	Codec *codec = micLedCodec(&afg);
	mMicLedReply[0] = mMicLedMode;
	mMicLedReply[1] = mMicLedState;
	mMicLedReply[5] = (UInt32)mMicLedSets;
	if (!codec) {
		mMicLedReply[2] = mMicLedReply[3] = mMicLedReply[4] = HDAC_INVALID;
		return;
	}
	nid_t cad = codec->cad;
	UInt32 mask = sendCommand(HDA_CMD_12BIT(cad, afg, 0xf16, 0), cad);
	UInt32 dir = sendCommand(HDA_CMD_12BIT(cad, afg, 0xf17, 0), cad);
	UInt32 data = sendCommand(HDA_CMD_12BIT(cad, afg, 0xf15, 0), cad);
	mMicLedReply[2] = ((mask & 0xff) << 16) | ((dir & 0xff) << 8) | (data & 0xff);
	mMicLedReply[3] = sendCommand(HDA_CMD_12BIT(cad, 0x1a, 0xf07, 0), cad);
	mMicLedReply[4] = rtkCoefRead(cad, 0x20, 0x35);
}

void VoodooHDADevice::analogJackPoll()
{
	char buf[1024];
	int len = 0;
	for (int c = 0; c < HDAC_CODEC_MAX; c++) {
		Codec *codec = mCodecs[c];
		if (!codec || codec->vendorId == INTEL_VENDORID)
			continue;
		for (int f = 0; f < codec->numFuncGroups; f++) {
			FunctionGroup *fg = &codec->funcGroups[f];
			if (fg->nodeType != HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO)
				continue;
			for (int nid = fg->startNode; nid < fg->endNode; nid++) {
				Widget *w = widgetGet(fg, nid);
				if (!w || !w->enable || w->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX)
					continue;
				UInt32 dev = HDA_CONFIG_DEFAULTCONF_DEVICE(w->pin.config);
				if (dev != 1 && dev != 2)	/* Speaker, HP Out */
					continue;
				nid_t cad = codec->cad;
				UInt32 sense = sendCommand(HDA_CMD_GET_PIN_SENSE(cad, nid), cad);
				UInt32 ctl = sendCommand(HDA_CMD_12BIT(cad, nid, 0xf07, 0), cad);
				UInt32 al = sendCommand(HDA_CMD_4BIT(cad, nid, 0xb, 0xa000), cad);
				UInt32 ar = sendCommand(HDA_CMD_4BIT(cad, nid, 0xb, 0x8000), cad);
				UInt32 eapd = sendCommand(HDA_CMD_12BIT(cad, nid, 0xf0c, 0), cad);
				bool hp = dev == 2 && HDA_CONFIG_DEFAULTCONF_CONNECTIVITY(w->pin.config) == 0;
				bool present = sense != HDAC_INVALID && (sense & (1U << 31));
				bool rtk256 = codec->vendorId == 0x10ec && (codec->deviceId == 0x0236 || codec->deviceId == 0x0256);
				if (hp && rtk256 && (!mRtkHpDone || present != mRtkHpLast)) {
					/* x3i: ALC236/256 headphone init at the first poll, after a wake and on each plug/unplug */
					rtkHpInit(codec, nid, present);
					mRtkHpDone = true;
					mRtkHpLast = present;
					ctl = sendCommand(HDA_CMD_12BIT(cad, nid, 0xf07, 0), cad);
					al = sendCommand(HDA_CMD_4BIT(cad, nid, 0xb, 0xa000), cad);
				}
				if (hp && present && ctl != HDAC_INVALID && (ctl & 0xc0) != 0xc0) {
					sendCommand(HDA_CMD_SET_PIN_WIDGET_CTRL(cad, nid, (ctl | 0xc0) & 0xff), cad);
					w->pin.ctrl = (ctl | 0xc0) & 0xff;
				}
				if (hp && present && HDA_PARAM_AUDIO_WIDGET_CAP_OUT_AMP(w->params.widgetCap) && al != HDAC_INVALID &&
						(al & 0x80))
					sendCommand(HDA_CMD_4BIT(cad, nid, 0x3, 0xb000 | (al & 0x7f)), cad);
				/* x3i: what the pin is fed from: conn select index -> nid, that node's stream/channel (DAC) and amp */
				UInt32 csel = sendCommand(HDA_CMD_12BIT(cad, nid, 0xf01, 0), cad);
				int src = (csel != HDAC_INVALID && (int)(csel & 0xff) < w->nconns) ? w->conns[csel & 0xff] : -1;
				UInt32 ssc = src > 0 ? sendCommand(HDA_CMD_12BIT(cad, src, 0xf06, 0), cad) : 0;
				UInt32 sal = src > 0 ? sendCommand(HDA_CMD_4BIT(cad, src, 0xb, 0xa000), cad) : 0;
				if (len < (int)sizeof(buf) - 130)
					len += snprintf(buf + len, sizeof(buf) - len, "cad%d pin%d %s sense %08x ctl %x amp %x/%x eapd %x "
							"src %d(sel %x) sc %x amp %x; ", (int)cad, nid, dev == 2 ? "HP" : "SPK", (unsigned)sense,
							(unsigned)ctl, (unsigned)al, (unsigned)ar, (unsigned)eapd, src, (unsigned)csel,
							(unsigned)ssc, (unsigned)sal);
			}
		}
	}
	for (int c = 0; c < HDAC_CODEC_MAX && len < (int)sizeof(buf) - 80; c++) {
		Codec *codec = mCodecs[c];
		if (codec && codec->vendorId == 0x10ec && (codec->deviceId == 0x0236 || codec->deviceId == 0x0256))
			len += snprintf(buf + len, sizeof(buf) - len, "coef46 %x 57/4 %x 57/3 %x 57/5 %x 45 %x 1b %x 49 %x 06 %x hpinit %d",
					(unsigned)rtkCoefRead(codec->cad, 0x20, 0x46), (unsigned)rtkCoefRead(codec->cad, 0x57, 0x04),
					(unsigned)rtkCoefRead(codec->cad, 0x57, 0x03), (unsigned)rtkCoefRead(codec->cad, 0x57, 0x05),
					(unsigned)rtkCoefRead(codec->cad, 0x20, 0x45), (unsigned)rtkCoefRead(codec->cad, 0x20, 0x1b),
					(unsigned)rtkCoefRead(codec->cad, 0x20, 0x49), (unsigned)rtkCoefRead(codec->cad, 0x20, 0x06), mRtkHpInits);
	}
	setProperty("VoodooHDA-Analog", buf);
}

/*
 * hdmi-audio x3e (vhda-lateprobe only): which Intel display-codec pins (nid 4..15) carry a sink, on any device entry
 * (presence or ELD valid).  MTL/ARL: 9 pins (ports A, B, TC1..TC4 ... per Linux patch_i915_tgl_hdmi map
 * {4,6,8,0xa,0xb,0xc,0xd,0xe,0xf}) but only 4 converters (3,5,7,9), so the stock parse gives converters to pins
 * 4/6/8/10 and disables 11..15: a USB-C (TC2+) display on pin 11+ never got an engine.  Sets vendor verb 0x781 bit 0
 * (all pins and converters visible) first, as setupIntelHdmi() does.  Caller holds mLock.  Result in mIntelSinkMask.
 */
UInt32 VoodooHDADevice::intelSinkScan(nid_t cad)
{
	UInt32 mask = 0;
	int len = 0;
	UInt32 v = sendCommand(HDA_CMD_12BIT(cad, 2, 0xF81, 0), cad);
	if (v != HDAC_INVALID && !(v & 1U))
		sendCommand(HDA_CMD_12BIT(cad, 2, 0x781, (v | 1U) & 255U), cad);
	for (nid_t nid = 4; nid <= 15; nid++) {
		UInt32 s = intelHdmiSensePin(cad, nid);
		if (intelSinkPresent(s))
			mask |= 1U << nid;
		if (len < (int)sizeof(mIntelSinkText) - 24)
			len += snprintf(mIntelSinkText + len, sizeof(mIntelSinkText) - len, " %d:%08x", (int)nid, (unsigned)s);
	}
	/* x3k: pin 4 (port A = the eDP, never a sink) keeps its association whenever any sink exists, so it takes the
	 * first converter (3), which every idle pin selects by default; the sinks get converters nothing else selects.
	 * This is the x3d layout in which the DELL played (pin 6 on converter 9). */
	if (mask)
		mask |= 1U << 4;
	mIntelSinkMask = mask;
	return mask & ~(1U << 4) ? mask : 0;
}

bool VoodooHDADevice::intelCodecProbed()
{
	for (int n = 0; n < HDAC_CODEC_MAX; n++)
		if (mCodecs[n] && mCodecs[n]->vendorId == INTEL_VENDORID)
			return true;
	return false;
}

/*
 * hdmi-audio x3, mode 3 (vhda-lateprobe=3): one more full link reset after start, the way a wake does it (suspend +
 * resume: codecs to D3, controller reset, codecs restored), so a display codec powered after the boot-time scan
 * announces itself in STATESTS as it does under Linux (display power held before the HDA reset).  Only when no stream
 * runs; at most twice per boot.  Called from the timer (workloop), mLock not held.
 */
void VoodooHDADevice::relinkForLateCodec()
{
	/* Linux hda_intel_init_chip: codec wake override on (i915 audio component; here XeGfx's "xgAudioCodecWake") and,
	 * on SKL-type Intel controllers, misc clock gating (PCI 0x48 CGCTL bit 6 MISCBDCGE) off around the link reset */
	IOService *xe = NULL;
	OSDictionary *match = IOService::serviceMatching("XeGfxResident");
	if (match) {
		xe = IOService::copyMatchingService(match);
		match->release();
	}
	bool wake = xe && xe->callPlatformFunction("xgAudioCodecWake", false, (void *)1, NULL, NULL, NULL) == kIOReturnSuccess;
	bool intel = (mDeviceId & 0xffff) == INTEL_VENDORID;
	UInt32 cgctl = intel ? mPciNub->configRead32(0x48) : 0;

	LOCK();
	for (int i = 0; i < mNumChannels; i++) {
		if (mChannels[i].flags & HDAC_CHN_RUNNING) {
			UNLOCK();
			if (wake)
				xe->callPlatformFunction("xgAudioCodecWake", false, (void *)0, NULL, NULL, NULL);
			if (xe)
				xe->release();
			if (!mRelinkSkipLogged)
				IOLog("VoodooHDA HDMI: relink waits, channel %d is running (retried every 2 s)\n", i);
			mRelinkSkipLogged = true;
			return;
		}
	}
	mRelinksLeft--;
	for (int i = 0; i < mNumChannels; i++)
		mChannels[i].flags |= HDAC_CHN_SUSPEND;
	for (int codecNum = 0; codecNum < HDAC_CODEC_MAX; codecNum++) {
		Codec *codec = mCodecs[codecNum];
		if (!codec)
			continue;
		for (int fg = 0; fg < codec->numFuncGroups; fg++)
			sendCommand(HDA_CMD_SET_POWER_STATE(codec->cad, codec->funcGroups[fg].nid, HDA_CMD_POWER_STATE_D3),
					codec->cad);
	}
	if (intel)
		mPciNub->configWrite32(0x48, cgctl & ~(1U << 6));
	bool ok = resetController(false);
	UInt16 before = readData16(HDAC_STATESTS);
	UNLOCK();
	if (!ok) {
		errorMsg("VoodooHDA HDMI: relink: controller did not enter reset\n");
		LOCK();
		for (int i = 0; i < mNumChannels; i++)
			mChannels[i].flags &= ~HDAC_CHN_SUSPEND;
		UNLOCK();
		if (intel)
			mPciNub->configWrite32(0x48, cgctl);
		if (wake)
			xe->callPlatformFunction("xgAudioCodecWake", false, (void *)0, NULL, NULL, NULL);
		if (xe)
			xe->release();
		return;
	}
	bool resumed = resume();
	if (intel)
		mPciNub->configWrite32(0x48, cgctl);
	if (wake)
		xe->callPlatformFunction("xgAudioCodecWake", false, (void *)0, NULL, NULL, NULL);
	if (xe)
		xe->release();
	mRelinkAt = mRelinksLeft > 0 ? mLateProbeTicks - 45 : 0;	/* the next try 90 s later, if still needed */
	mRelinkSkipLogged = false;
	IOLog("VoodooHDA HDMI: relink %s (STATESTS before 0x%04x after 0x%04x, codec wake override %s, CGCTL 0x%08x, %d left)\n",
			resumed ? "done" : "FAILED", (unsigned)before, (unsigned)readData16(HDAC_STATESTS),
			wake ? "held" : (xe ? "refused (XeGfx A1 off?)" : "unavailable (no XeGfxResident)"), (unsigned)cgctl, mRelinksLeft);
}

/*
 * hdmi-audio (opt-in, boot-arg vhda-lateprobe=1|2 or -vhdalateprobe; off by default).
 * scanCodecs() reads STATESTS once, about a second into boot. On Meteor/Arrow Lake the
 * Intel display codec (8086:281D, codec address 2) only answers once the display driver has
 * powered the audio well and pulsed codec wake, which XeGfx does later, so it is never probed.
 * Called from the timer (workloop thread, mLock not held): probe codecs that have signalled
 * STATESTS since start (mode 2: also try address 2 directly), then create their engines.
 * mChannels has room reserved at boot (audioBindAssociation) so live engines never see it move.
 */
void VoodooHDADevice::lateProbeCodecs()
{
	int oldNumChannels, n;
	UInt16 stateStatus, mask;

	LOCK();
	stateStatus = readData16(HDAC_STATESTS);
	mask = stateStatus & HDAC_STATESTS_SDIWAKE_MASK;
	mLateTick++;
	/* d3 (3.7.5d3): the mode 2 guess at address 2 is only a fallback for a codec that never raises its STATESTS bit.
	 * The first tick (2 s after start) always came before XeGfx had powered/woken the display codec (A1 audio at
	 * ~+2.3 s), so the guess was a guaranteed miss: a 20 ms verb timeout under mLock plus a TIMEOUT error line on
	 * every boot.  Wait for the real STATESTS bit, and guess only from the 4th pass on (8 s), quietly and with a
	 * single 2 ms wait. */
	UInt16 guessBit = 0;
	if (mLateProbeMode >= 2 && !(stateStatus & (1U << 2)) && mLateTick >= 4)
		guessBit = (1U << 2);
	mask |= guessBit;
	for (n = 0; n < HDAC_CODEC_MAX; n++)
		if (mCodecs[n])
			mask &= ~(1U << n);
	if (!mask) {
		UNLOCK();
		return;
	}
	if (mChannelsCap - mNumChannels < 50) {
		errorMsg("VoodooHDA HDMI: late probe: no channel room (%d of %d used)\n", mNumChannels, mChannelsCap);
		mLateProbeTicks = 0;
		UNLOCK();
		return;
	}
	oldNumChannels = mNumChannels;
	enableMsgBuffer(true);
	mLateProbing = true;
	for (n = 0; n < HDAC_CODEC_MAX; n++) {
		if (!(mask & (1U << n)))
			continue;
		Codec *codec = (Codec *) allocMem(sizeof (*codec));
		if (!codec)
			continue;
		bzero(codec, sizeof (*codec));
		codec->cad = n;
		codec->lateProbed = true;
		mCodecs[n] = codec;
		bool guess = (guessBit & (1U << n)) != 0;
		if (guess) {
			mSendQuiet = true;
			mSendRetries = 1;
		}
		UInt32 id = sendCommand(HDA_CMD_GET_PARAMETER(n, 0, HDA_PARAM_VENDOR_ID), n);
		mSendQuiet = false;
		mSendRetries = 0;
		if (id == HDAC_INVALID || id == 0) {
			/* not there (mode 2 guess, or a stale bit): forget it, try again next tick */
			mCodecs[n] = NULL;
			freeMem(codec);
			continue;
		}
		IOLog("VoodooHDA HDMI: late codec #%d (STATESTS 0x%04x) id 0x%08x, probing\n", n,
				(unsigned)stateStatus, (unsigned)id);
		if ((id >> 16) == INTEL_VENDORID) {
			/* x3e: probe the display codec only once a display sink shows on one of its pins (XeGfx writes the
			 * ELDs right after it powers the codec), at most 10 ticks late; the pins with a sink then get the
			 * converters (widgetPinGetConfig) */
			UInt32 sinks = intelSinkScan(n);
			if (!sinks && mIntelDefer < 10) {
				mIntelDefer++;
				mCodecs[n] = NULL;
				freeMem(codec);
				continue;
			}
		}
		/* clear only this codec's status bit, once it answers (a codec that signals before it
		 * responds is retried on the next tick) */
		writeData16(HDAC_STATESTS, (UInt16)(1U << n));
		probeCodec(codec);
		dumpMsg("Codec #%d: %s (vendor ID: %04x, device ID: %04x) [late]\n", codec->cad,
				findCodecName(codec), codec->vendorId, codec->deviceId);
		if (codec->vendorId == INTEL_VENDORID)
			mLateProbeTicks = 0;	/* the display codec is what we were waiting for */
	}
	mLateProbing = false;
	enableMsgBuffer(false);
	UNLOCK();

	for (n = oldNumChannels; n < mNumChannels; n++) {
		Channel *channel = &mChannels[n];
		if (!channel->pcmDevice || !channel->buffer || !channel->numBlocks) {
			logMsg("VoodooHDA HDMI: late channel %d not usable, no engine\n", n);
			mLateSkipped++;
			continue;
		}
		if (!createAudioEngine(channel)) {
			errorMsg("VoodooHDA HDMI: createAudioEngine for late channel %d failed\n", n);
			mLateSkipped += 100;
		}
	}
	IOLog("VoodooHDA HDMI: late probe done, channels %d -> %d, HDMI engines %d\n",
			oldNumChannels, mNumChannels, mNumHDMIEngines);
}

void VoodooHDADevice::streamSetup(Channel *channel)
{
	AudioAssoc *assoc = &channel->funcGroup->audio.assocs[channel->assocNum];
	int totalchn;
  int totalextchn;
	nid_t cad = channel->funcGroup->codec->cad;
	UInt16 format, digFormat;
	const static
	UInt16 chmap[2][5] = {{ 0x0010, 0x0001, 0x0201, 0x0321, 0x0321 }, /* 5.1 */
                        { 0x0010, 0x0001, 0x2201, 0x3321, 0x4321 }};/* 7.1 */
	int map = -1;
	
	totalchn = AFMT_CHANNEL(channel->format);
  totalextchn = AFMT_EXTCHANNEL(channel->format);
	if (!totalchn) {
		if (channel->format & (AFMT_STEREO | AFMT_AC3)) { //Slice - AC3 supports more then Stereo, but here we force 2
			totalchn = 2;
		} else
			totalchn = 1;
	}

	format = 0;
	if (channel->format & AFMT_S16_LE)
		format |= channel->bit16 << 4;
	else if (channel->format & AFMT_S32_LE)
		format |= channel->bit32 << 4;
	else
		format |= 1 << 4;

	for (int i = 0; gRateTable[i].rate; i++) {
		if (gRateTable[i].valid && (channel->speed == gRateTable[i].rate)) {
			format |= gRateTable[i].base;
			format |= gRateTable[i].mul;
			format |= gRateTable[i].div;
			break;
		}
	}

	format |= (totalchn - 1);
	//Slice - from BSD
	/* Set channel mapping for known speaker setups. */
	if (assoc->pinset == 0x0007 || assoc->pinset == 0x0013) // Standard 5.1 
		map = 0;
	 else if (assoc->pinset == 0x0017) // Standard 7.1 
		map = 1;
	
  digFormat = HDA_CMD_SET_DIGITAL_CONV_FMT1_DIGEN; // | HDA_CMD_SET_DIGITAL_CONV_FMT1_COPY;
	if (channel->format & AFMT_AC3)
		digFormat |= HDA_CMD_SET_DIGITAL_CONV_FMT1_NAUDIO;
	
	intelHdmiPrepareStream(channel);

	writeData16(channel->off + HDAC_SDFMT, format);
    
	/* AppleGFXHDA never uses stripe mode for HDMI audio.  Stripe causes
	 * FIFO errors (SDSTS_FIFOE) on AMD/ATI GPU HDA controllers, producing
	 * distorted / crackling audio.  Disable stripe for digital (HDMI/DP)
	 * outputs; keep it only for analog multi-channel on Intel PCH. */
	if (assoc->digital)
		channel->stripectl = 0;
	else
		channel->stripectl = calculateStripectl(static_cast<UInt8>(mSDO), channel->stripecap, format);

	for (int i = 0, chn = 0; channel->io[i] != -1; i++) {
		Widget *widget;
		int c, cchn;

		widget = widgetGet(channel->funcGroup, channel->io[i]);
		if (!widget)
			continue;

		/* If HP redirection is enabled, but failed to use same DAC make last DAC one to duplicate first one. */
		if (assoc->fakeredir && i == (assoc->pincnt - 1)) {
			c = (channel->streamId << 4);
			chn = 0;
		} else {
			if (map >= 0) /* Map known speaker setups. */
				chn = (((chmap[map][totalchn / 2] >> i * 4) & 0xf) - 1) * 2;
			if (chn < 0 || chn >= totalchn) {
				/* This is until OSS will support multichannel. Should be: c = 0; to disable unused DAC */
				c = 0;
			} else {
				c = (channel->streamId << 4) | chn;
			}			
		}		
		if(mVerbose >= 2)
			logMsg("PCMDIR_%s: Stream setup nid=%d format=%08lx speed=%ld , dfmt=0x%04x, chan=0x%04x, stripe=%d\n",
				   (channel->direction == PCMDIR_PLAY) ?"PLAY" : "REC", channel->io[i], 
				   (long unsigned int)channel->format, (long int)channel->speed, digFormat, c, channel->stripectl);
		
		
//		logMsg("PCMDIR_%s: Stream setup nid=%d: format=0x%04x, digFormat=0x%04x\n",
//				(channel->direction == PCMDIR_PLAY) ? "PLAY" : "REC", channel->io[i], format, digFormat);
		sendCommand(HDA_CMD_SET_CONV_FMT(cad, channel->io[i], format), cad);
		if (HDA_PARAM_AUDIO_WIDGET_CAP_DIGITAL(widget->params.widgetCap)) {
			/* Send BOTH digital converter verbs matching AppleGFXHDA:
			 * 0x70e (FMT2/IEC60958 category) FIRST, then 0x70d (FMT1/enable) */
			UInt8 digFmt2 = (channel->format & AFMT_AC3) ? 0x19 : 0x01; /* category code */
			sendCommand(HDA_CMD_12BIT(cad, channel->io[i], 0x70e, digFmt2), cad);
			sendCommand(HDA_CMD_SET_DIGITAL_CONV_FMT1(cad, channel->io[i], digFormat), cad);
		}
		sendCommand(HDA_CMD_SET_CONV_STREAM_CHAN(cad, channel->io[i], c), cad);
		if (!c)
			continue;
		if (HDA_PARAM_AUDIO_WIDGET_CAP_STRIPE(widget->params.widgetCap))
			sendCommand(HDA_CMD_SET_STRIPE_CONTROL(cad, channel->io[i], channel->stripectl), cad);
		cchn = HDA_PARAM_AUDIO_WIDGET_CAP_CC(widget->params.widgetCap);
		if (cchn > 1 && chn < totalchn) {
			cchn = min(cchn, totalchn - chn - 1);
			sendCommand(HDA_CMD_SET_CONV_CHAN_COUNT(cad, channel->io[i], cchn), cad);
		}
		if (HDA_PARAM_AUDIO_WIDGET_CAP_DIGITAL(widget->params.widgetCap))
			streamHDMIorDPExtraSetup(channel, channel->io[i], assoc, totalchn, totalextchn);

		chn += cchn + 1;
	}

	intelHdmiFinishStream(channel);
}

/*
 * The display codec reset also clears the pin's output enable and leaves its
 * amp muted. After stream setup, enable the pin output and unmute it, as
 * AppleHDA does last (recorded on macOS Sequoia, where HDMI audio works).
 */
void VoodooHDADevice::intelHdmiFinishStream(Channel *channel)
{
	Codec *codec = channel->funcGroup->codec;
	nid_t cad = codec->cad;
	nid_t pin = getHDMIPinForChannel(channel);

	if (!codec->intelVendorNid || pin == (nid_t)-1)
		return;

	sendCommand(HDA_CMD_SET_PIN_WIDGET_CTRL(cad, pin, 0x40), cad);
	sendCommand(HDA_CMD_SET_AMP_GAIN_MUTE(cad, pin, 0xb000), cad);
}

void VoodooHDADevice::streamHDMIorDPExtraSetup(Channel *channel, nid_t dac, AudioAssoc *assoc, int totalchn, int totalext)
{
  FunctionGroup* funcGroup = channel->funcGroup;
	UInt8 csum;
	UInt16 AudioInfopacketBufferSize = 0xFFFFU;
	nid_t cad = funcGroup->codec->cad;
	nid_t nid_pin;
	Widget *widget_pin;
	bool atiCodec = isAtiHdmiCodec(funcGroup->codec);
	bool isDP_conn, useStandardPath = true;
	IOLog("VoodooHDA HDMI: streamSetup dac=%d ati=%d totalchn=%d totalext=%d codec=0x%04x:0x%04x\n",
		  dac, atiCodec, totalchn, totalext, funcGroup->codec->vendorId, funcGroup->codec->deviceId);

  /* Mapping formats to HDMI channel allocations. */
//  const static UInt8 hdmica[2][8] =
//  /*  1     2     3     4     5     6     7     8  */
//  {{ 0x02, 0x00, 0x04, 0x08, 0x0a, 0x0e, 0x12, 0x12 }, /* x.0 */
//   { 0x01, 0x03, 0x01, 0x03, 0x09, 0x0b, 0x0f, 0x13 }}; /* x.1 */
  /* Mapping formats to HDMI channels order. */
  const static UInt32 hdmich[2][8] =
  /*  1  /  5     2  /  6     3  /  7     4  /  8  */
  {{ 0xFFFF0F00, 0xFFFFFF10, 0xFFF2FF10, 0xFF32FF10,
     0xFF324F10, 0xF5324F10, 0x54326F10, 0x54326F10 }, /* x.0 */
   { 0xFFFFF000, 0xFFFF0100, 0xFFFFF210, 0xFFFF2310,
     0xFF32F410, 0xFF324510, 0xF6324510, 0x76325410 }}; /* x.1 */


	for (int j = 0; j < 16; j++) {
		if (assoc->dacs[j] != dac)
			continue;
		nid_pin = assoc->pins[j];
		widget_pin = widgetGet(funcGroup, nid_pin);
		if (!widget_pin)
			continue;
		if (!HDA_PARAM_PIN_CAP_DP(widget_pin->pin.cap) &&
			!HDA_PARAM_PIN_CAP_HDMI(widget_pin->pin.cap))
			continue;
    
    isDP_conn = widget_pin->eld != NULL && widget_pin->eld_len >= 6 && ((widget_pin->eld[5] >> 2) & 0x3) == 1;

		/*
		 * The default mapping is 0x00, 0x11, 0x32, 0x23, 0x44, 0x55, 0x66, 0x77
		 *   PC channel layout is
		 *   ch 0 - FL, ch 1 - FR, ch 2 - FC, ch 3 - LFE, ch 4 - RL, ch 5 - RR, ch 6 - SL,  ch 7 - SR
		 *   HDMI ASP channel layout is
		 *   ch 1 - FL, ch 2 - FR, ch 3 - LFE, ch 4 - FC, ch 5 - RL, ch 6 - RR, ch 7 - RLC, ch 8 - RRC
		 */

		/*
		 * Ensure GPU audio pipe is enabled and re-read ELD at stream start.
		 * GPU driver may have programmed ELD after our initial read at boot.
		 */
		if (atiCodec && mFBNotifier)
			mFBNotifier->ensureAudioPipeEnabled(cad, nid_pin);

    if (atiCodec) {
    logMsg("VoodooHDA HDMI: streamSetup nid_pin=%d dac=%d eld_len=%d (before re-read) pinCap=0x%08x\n",
			  nid_pin, dac, widget_pin->eld_len, (unsigned)widget_pin->pin.cap);
      
      // 🔧 FIX: Не вызывать hdaa_eld_handler, если ELD уже успешно получен из Framebuffer.
      // AMD кодеки часто отдают presence=0 на ранних этапах streamSetup, что приводит
      // к затиранию корректного ELD, внедренного через VoodooHDAFramebufferNotifier.
      if (widget_pin->eld_len == 0) {
        logMsg("VoodooHDA HDMI: nid=%d ELD is empty, attempting hdaa_eld_handler fallback\n", nid_pin);
        hdaa_eld_handler(widget_pin);
      } else {
        logMsg("VoodooHDA HDMI: nid=%d preserving existing FRAMEBUFFER ELD (len=%d), skipping hdaa_eld_handler\n", nid_pin, widget_pin->eld_len);
      }

//    hdaa_eld_handler(widget_pin);
    logMsg("VoodooHDA HDMI: streamSetup nid_pin=%d eld_len=%d (after re-read)\n",
			  nid_pin, widget_pin->eld_len);

		/*
		 * Determine which path to use:
		 *  - If standard DIP_SIZE works → use standard HDA path (chan_slot + infoframe)
		 *  - Else if ATI codec → use ATI verbs (multichannel + channel_allocation)
		 *
		 * On macOS, Apple GPU drivers often program standard HDA ELD even for ATI codecs,
		 * so we try standard first. This is critical for DP→HDMI adapters.
		 */
		UInt32 dipSizeTest = sendCommand(HDA_CMD_GET_HDMI_DIP_SIZE(cad, nid_pin, 0x00), cad);
		useStandardPath = (dipSizeTest != HDA_INVALID) && ((dipSizeTest & 0xff) > 0);

    logMsg("VoodooHDA HDMI: streamSetup nid_pin=%d DIP_SIZE(0x00)=0x%08x -> useStandard=%d ati=%d\n",
			  nid_pin, (unsigned)dipSizeTest, useStandardPath, atiCodec);
    }

    int ca = 0;
    uint8_t spkalloc = 0;
		if (atiCodec && !useStandardPath) {
			/*
			 * ATI/AMD HDMI channel mapping via vendor-specific verbs.
			 * Used when standard HDA DIP infoframe is not available.
			 */
      if (spkalloc == 0 && widget_pin->eld && widget_pin->eld_len > 4) {
        spkalloc = widget_pin->eld[4];
        logMsg("VoodooHDA HDMI: ELD spkalloc=0x%02x from eld[4] (len=%d)", spkalloc, widget_pin->eld_len);
      }
      
      if (spkalloc == 0) {
        // Можно попробовать прочитать speaker allocation из EDID
        spkalloc = 0x03;  // Ваш телевизор поддерживает 2.1
        logMsg("VoodooHDA HDMI: using default spkalloc=0x03");
      }
      
      // Convert speaker allocation bits to HDMI channel allocation
      // Speaker bits: FL/FR=0x01, LFE=0x02, FC=0x04, RL/RR=0x10, etc.
      // Convert speaker allocation bits to HDMI channel allocation
      // Standard mapping from CEA-861 speaker allocation to HDMI CA
      switch (spkalloc) {
        case 0x00:  // No speakers specified, assume stereo
        case 0x01:  // FL/FR only
          ca = 0x00;  // 2.0
          logMsg("VoodooHDA HDMI: spkalloc=0x%02x -> ca=0x00 (2.0 stereo)", spkalloc);
          break;
        case 0x02:  // LFE only
          ca = 0x08;  // 0.1
          logMsg("VoodooHDA HDMI: spkalloc=0x%02x -> ca=0x08 (0.1)", spkalloc);
          break;
        case 0x03:  // FL/FR + LFE
          ca = 0x04;  // 2.1
          logMsg("VoodooHDA HDMI: spkalloc=0x%02x -> ca=0x04 (2.1)", spkalloc);
          break;
        case 0x04:  // FL/FR/FC
          ca = 0x04;  // 3.0
          break;
        case 0x05:  // FL/FR/FC + LFE
          ca = 0x06;  // 3.1
          break;
        case 0x06:  // FL/FR + FC + RL/RR
          ca = 0x0a;  // 5.0
          break;
        case 0x07:  // FL/FR/FC/LFE/RL/RR (5.1)
          ca = 0x0e;  // 5.1
          logMsg("VoodooHDA HDMI: spkalloc=0x%02x -> ca=0x0e (5.1)", spkalloc);
          break;
        case 0x0b:  // FL/FR/FC/LFE/RL/RR + FCH
        case 0x0f:  // FL/FR/FC/LFE/RL/RR + RLC/RRC (7.1)
          ca = 0x12;  // 7.1
          logMsg("VoodooHDA HDMI: spkalloc=0x%02x -> ca=0x12 (7.1)", spkalloc);
          break;
        default:
          ca = 0x00;  // Default stereo
          logMsg("VoodooHDA HDMI: unknown spkalloc=0x%02x, using stereo", spkalloc);
          break;
      }
      
//			int ca = hdmica[totalext == 0 ? 0 : 1][totalchn - 1];
      logMsg("VoodooHDA HDMI: ATI verb path nid_pin=%d ca=0x%02x totalchn=%d\n",
				  nid_pin, ca, totalchn);

			/* Set multichannel slots using ATI paired-mode verbs.
			 * Format (matching AppleGFXHDA): data = (base_slot << 4) | enable_bit
			 * enable_bit = 1 if this channel pair is active, 0 if not. */
			static const UInt16 ati_paired_verbs[4] = {
				ATI_VERB_SET_MULTICHANNEL_01,
				ATI_VERB_SET_MULTICHANNEL_23,
				ATI_VERB_SET_MULTICHANNEL_45,
				ATI_VERB_SET_MULTICHANNEL_67
			};

			for (int k = 0; k < 4; k++) {
				int base_slot = k * 2;
				int enable = (base_slot < totalchn) ? 1 : 0;
				UInt32 val = (base_slot << 4) | enable;
				sendCommand(ATI_CMD_12BIT(cad, nid_pin, ati_paired_verbs[k], val), cad);
				IOLog("VoodooHDA HDMI: ATI MC%d%d=0x%02x\n", base_slot, base_slot+1, val);
			}

			sendCommand(ATI_CMD_12BIT(cad, nid_pin, ATI_VERB_SET_CHANNEL_ALLOCATION, ca), cad);
			IOLog("VoodooHDA HDMI: ATI CA=0x%02x pinCtrl=0x%02x\n", ca, widget_pin->pin.ctrl);

			if (HDA_PARAM_PIN_CAP_HDMI(widget_pin->pin.cap) &&
				HDA_PARAM_PIN_CAP_HBR(widget_pin->pin.cap)) {
				UInt32 hbr = ((channel->format & AFMT_AC3) && (totalchn == 8)) ? ATI_HBR_ENABLE : 0;
				sendCommand(ATI_CMD_12BIT(cad, nid_pin, ATI_VERB_SET_HBR_CONTROL, hbr), cad);
			}

			logMsg("ATI HDMI verb path: nid=%d ca=0x%02x totalchn=%d\n", nid_pin, ca, totalchn);

			/*
			 * Ensure pin OUT is enabled.  AppleGFXHDA always sends
			 * SET_PIN_WIDGET_CTRL via Path::enable.  ATI pin caps may
			 * not report HDMI/HBR bits, so the standard HBR block
			 * (below) never fires — we must do it explicitly.
			 */
			widget_pin->pin.ctrl |= 0x40; /* OUT_ENABLE */
			sendCommand(HDA_CMD_SET_PIN_WIDGET_CTRL(cad, nid_pin, widget_pin->pin.ctrl), cad);

			/*
			 * AppleGFXHDA always sends standard HDA channel slots (0x734) and
			 * enables DIP transmission (0x732=0xc0) even on ATI codecs with
			 * DIP_SIZE=0.  Without DIP_XMIT the monitor never sees the Audio
			 * InfoFrame and won't decode audio.
			 */
			for (int k = 0; k < 8; k++) {
				UInt16 slotVerb;
				if (k < totalchn) {
					slotVerb = (((hdmich[totalext == 0 ? 0 : 1][totalchn - 1] >> (k * 4)) & 0xf) << 4) | k;
				} else {
					slotVerb = 0xf0 | k;  /* unused slot: slot=0xf, channel=k */
				}
				sendCommand(HDA_CMD_SET_HDMI_CHAN_SLOT(cad, nid_pin, slotVerb), cad);
			}

			/*
			 * Write Audio InfoFrame via DIP verbs even with DIP_SIZE=0.
			 * ATI codecs may still accept DIP_DATA writes; without the
			 * InfoFrame content the monitor sees an empty packet and
			 * won't decode audio.  Matches standard HDA path (lines below).
			 */
			{
        // ===== Единый расчёт PB0 и Checksum =====
        UInt8 sf = 0;
        switch (channel->speed) {
          case 32000: sf = 1; break;
          case 44100: sf = 2; break;
          case 48000: sf = 3; break;
          case 88200: sf = 4; break;
          case 96000: sf = 5; break;
          case 176400: sf = 6; break;
          case 192000: sf = 7; break;
          default: sf = 3; break;
        }
        UInt8 ss = 0;
        if (channel->format & AFMT_S16_LE) ss = 1;
        else if (channel->format & AFMT_S32_LE) {
          switch (channel->bit32) {
            case 2: ss = 2; break;
            case 3:
            case 4:
            default: ss = 3; break;
          }
        }
        UInt8 ct = (channel->format & AFMT_AC3) ? 1 : 0;
        UInt8 cc = (totalchn > 0) ? (totalchn - 1) : 0;
        UInt8 pb0 = ((sf & 0x3) << 6) | ((ss & 0x3) << 4) | ((ct & 0x1) << 3) | (cc & 0x7);
        
        // Заголовочные байты: DP vs HDMI
        UInt8 byte1 = 0x84;
        UInt8 byte2 = isDP_conn ? 0x1b : 0x01;
        UInt8 byte3 = isDP_conn ? 0x44 : 0x0a;
        
        //int ca = hdmica[totalext == 0 ? 0 : 1][totalchn - 1];
        UInt8 csum = -(byte1 + byte2 + byte3 + pb0 + ca);


				/* Stop transmission */
				sendCommand(HDA_CMD_SET_HDMI_DIP_INDEX(cad, nid_pin, 0x00), cad);
				sendCommand(HDA_CMD_SET_HDMI_DIP_XMIT(cad, nid_pin, 0x00), cad);

				/* Write Audio InfoFrame header + data */
        sendCommand(HDA_CMD_SET_HDMI_DIP_INDEX(cad, nid_pin, 0x00), cad);
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, byte1), cad);  /* type: Audio */
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, byte2), cad);  /* version */
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, byte3), cad);  /* length */
        if (!isDP_conn)
            sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, csum), cad);  /* checksum */
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, pb0), cad);   /* CC */
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, 0x00), cad);  /* CT/SF/SS */
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, 0x00), cad);  /* format */
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, ca), cad);    /* CA */

				/* Start transmission */
				sendCommand(HDA_CMD_SET_HDMI_DIP_INDEX(cad, nid_pin, 0x00), cad);
				sendCommand(HDA_CMD_SET_HDMI_DIP_XMIT(cad, nid_pin, 0xc0), cad);
			}
      logMsg("VoodooHDA HDMI: ATI path + CHAN_SLOT + InfoFrame + DIP_XMIT=0xc0 nid=%d ca=0x%02x chn=%d\n",
				  nid_pin, ca, totalchn);
			continue;
		}

		/* === Standard HDA path (Intel, Nvidia, ATI with macOS GPU driver) === */
    logMsg("VoodooHDA HDMI: standard HDA path nid_pin=%d\n", nid_pin);

		/* Set channel mapping (standard HDA). */
		for (int k = 0; k < 8; k++)
			sendCommand(HDA_CMD_SET_HDMI_CHAN_SLOT(cad, nid_pin,
												   (((hdmich[totalext == 0 ? 0 : 1][totalchn - 1]>> (k * 4)) & 0xf) << 4) | k), cad);

		/*
		 * Note on HBR (High Bit Rate)
		 *   When sending encoded audio with bit rate > 6.144 mbps, HDMI requires using HBR.
		 *   This corresponds to 96 or 192 KHz frame rate, 16 bits/sample, 8 channels in HDA.
		 *   At present, VoodooHDA supportes AFMT_AC3 with
		 *     frame rates 32 - 48 KHz, 16 bits/sample, 2 channels.  So HBR is not needed.
		 */
    /*
     * Enable High Bit Rate (HBR) Encoded Packet Type
     * (EPT), if supported and needed (8ch data).
     */
    if (HDA_PARAM_PIN_CAP_HDMI(widget_pin->pin.cap) &&
        HDA_PARAM_PIN_CAP_HBR(widget_pin->pin.cap)) {
      widget_pin->pin.ctrl &= ~HDA_CMD_SET_PIN_WIDGET_CTRL_VREF_ENABLE_MASK;
      if ((channel->format & AFMT_AC3) && (totalchn == 8))
        widget_pin->pin.ctrl |= 0x03;
      sendCommand(HDA_CMD_SET_PIN_WIDGET_CTRL(cad, nid_pin, widget_pin->pin.ctrl), cad);
    }


		/*
		 * Find size of Audio Infoframe buffer to see if it can be used.
		 * On some HDMI codecs, if HDMI is not connected by graphics card driver,
		 *   the Infoframe buffer has zero length.
		 */
		if (AudioInfopacketBufferSize == 0xFFFFU) {
			AudioInfopacketBufferSize = static_cast<UInt16>(sendCommand(HDA_CMD_GET_HDMI_DIP_SIZE(cad, nid_pin, 0x00), cad)) + 1U;
      logMsg("VoodooHDA HDMI: nid_pin=%d AudioInfopacketBufferSize=%u\n", nid_pin, AudioInfopacketBufferSize);
		}

		if (AudioInfopacketBufferSize < 10U) {
      logMsg("VoodooHDA HDMI: nid_pin=%d infoframe buffer too small (%u), skipping\n", nid_pin, AudioInfopacketBufferSize);
			continue;
		}

		/*
		 * Send Audio Infoframe
		 */

		/* Stop audio infoframe transmission. */
		sendCommand(HDA_CMD_SET_HDMI_DIP_INDEX(cad, nid_pin, 0x00), cad);
		sendCommand(HDA_CMD_SET_HDMI_DIP_XMIT(cad, nid_pin, 0x00), cad);

		/* Clear audio infoframe buffer. */
		sendCommand(HDA_CMD_SET_HDMI_DIP_INDEX(cad, nid_pin, 0x00), cad);
		for (int k = 0; k < static_cast<int>(AudioInfopacketBufferSize); k++)
			sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, 0x00), cad);
		
		/* Write HDMI/DisplayPort audio infoframe. */
		sendCommand(HDA_CMD_SET_HDMI_DIP_INDEX(cad, nid_pin, 0x00), cad);
    if (mNotificationObj) {
	    uint32_t connectorType = 0U;
	    uint32_t mask = getMonitorNameAndConnectorType(mNotificationObj, cad, nid_pin, static_cast<const char**>(NULL), &connectorType);
	    if (mask & 2U)
			isDP_conn = (connectorType == 0x400U);
    }
    logMsg("VoodooHDA HDMI: nid_pin=%d infoframe: eld_len=%d conn_type=%s ca=0x%02x totalchn=%d\n",
			  nid_pin, widget_pin->eld_len, isDP_conn ? "DP" : "HDMI",
			  ca, totalchn);
    
    UInt8 byte1 = 0x84;
    UInt8 byte2 = isDP_conn ? 0x1b : 0x01;
    UInt8 byte3 = isDP_conn ? 0x44 : 0x0a;
    
    sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, byte1), cad);
    sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, byte2), cad);
    sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, byte3), cad);

    if (!isDP_conn) {
        csum = 0;
        csum -= byte1 + byte2 + byte3 + (totalchn - 1) + ca;
        sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, csum), cad);
    }
    sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, totalchn - 1), cad);
    sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, 0x00), cad);
    sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, 0x00), cad);
    sendCommand(HDA_CMD_SET_HDMI_DIP_DATA(cad, nid_pin, ca), cad);
    
    /* Start audio infoframe transmission. */
    sendCommand(HDA_CMD_SET_HDMI_DIP_INDEX(cad, nid_pin, 0x00), cad);
    sendCommand(HDA_CMD_SET_HDMI_DIP_XMIT(cad, nid_pin, 0xc0), cad);
  }
}

void VoodooHDADevice::streamStop(Channel *channel)
{
	UInt32 ctl;

	ctl = readData8(channel->off + HDAC_SDCTL0);
	ctl &= ~(HDAC_SDCTL_IOCE | HDAC_SDCTL_FEIE | HDAC_SDCTL_DEIE | HDAC_SDCTL_RUN);
	writeData8(channel->off + HDAC_SDCTL0, ctl);

	channel->flags &= ~HDAC_CHN_RUNNING;

	ctl = readData32(HDAC_INTCTL);
	ctl &= ~(1 << (channel->off >> 5));
	writeData32(HDAC_INTCTL, ctl);
}

void VoodooHDADevice::streamStart(Channel *channel)
{
  UInt32 ctl;
  
  channel->flags |= HDAC_CHN_RUNNING;
  
  ctl = readData32(HDAC_INTCTL);
  ctl |= 1 << (channel->off >> 5);
  writeData32(HDAC_INTCTL, ctl);
  writeData8(channel->off + HDAC_SDSTS, HDAC_SDSTS_DESE | HDAC_SDSTS_FIFOE | HDAC_SDSTS_BCIS);

  if (channel->stripectl) {
    ctl = readData8(channel->off + HDAC_SDCTL2);
    ctl &= ~HDAC_SDCTL2_STRIPE_MASK;
    ctl |= channel->stripectl << HDAC_SDCTL2_STRIPE_SHIFT;
    writeData8(channel->off + HDAC_SDCTL2, ctl);
  }
  
  ctl = readData8(channel->off + HDAC_SDCTL0);
  ctl |= HDAC_SDCTL_IOCE | HDAC_SDCTL_FEIE | HDAC_SDCTL_DEIE | HDAC_SDCTL_RUN;
//  ctl &= ~(HDAC_SDCTL_IOCE | HDAC_SDCTL_FEIE | HDAC_SDCTL_DEIE | HDAC_SDCTL_RUN);
//  ctl |= (HDAC_SDCTL_IOCE | HDAC_SDCTL_RUN);
  writeData8(channel->off + HDAC_SDCTL0, ctl);
}

void VoodooHDADevice::streamReset(Channel *channel)
{
	int timeout = 1000;
	int to = timeout;
	UInt32 ctl;

	ctl = readData8(channel->off + HDAC_SDCTL0);
	ctl |= HDAC_SDCTL_SRST;
	writeData8(channel->off + HDAC_SDCTL0, ctl);
	do {
		ctl = readData8(channel->off + HDAC_SDCTL0);
		if (ctl & HDAC_SDCTL_SRST)
			break;
		IODelay(10);
	} while (--to);
	if (!(ctl & HDAC_SDCTL_SRST))
		errorMsg("timeout in reset\n");
	ctl &= ~HDAC_SDCTL_SRST;
	writeData8(channel->off + HDAC_SDCTL0, ctl);
	to = timeout;
	do {
		ctl = readData8(channel->off + HDAC_SDCTL0);
		if (!(ctl & HDAC_SDCTL_SRST))
			break;
		IODelay(10);
	} while (--to);
	if (ctl & HDAC_SDCTL_SRST)
		errorMsg("can't reset!\n");
}

void VoodooHDADevice::streamSetId(Channel *channel)
{
	UInt32 ctl;

	ctl = readData8(channel->off + HDAC_SDCTL2);
	ctl &= ~(HDAC_SDCTL2_STRM_MASK | HDAC_SDCTL2_STRIPE_MASK);
	ctl |= channel->streamId << HDAC_SDCTL2_STRM_SHIFT;
	writeData8(channel->off + HDAC_SDCTL2, ctl);
}

/*******************************************************************************************/
/*******************************************************************************************/

void VoodooHDADevice::bdlSetup(Channel *channel)
{
	BdlEntry *bdlEntry;
	UInt64 addr;
	UInt32 blockSize, numBlocks;

	addr = (UInt64) channel->buffer->physAddr;
	bdlEntry = (BdlEntry *) channel->bdlMem->virtAddr;

	blockSize = channel->blockSize;
	numBlocks = channel->numBlocks;

	for (UInt32 n = 1; n <= numBlocks; n++, bdlEntry++) {
		bdlEntry->addrl = (UInt32) addr;
		bdlEntry->addrh = (UInt32) (addr >> 32);
		bdlEntry->len = ((n == numBlocks) ? (blockSize - channel->slack) : blockSize);
    bdlEntry->ioc = (n == numBlocks); 
		addr += bdlEntry->len;
	}

	writeData32(channel->off + HDAC_SDCBL, blockSize * numBlocks - channel->slack);
	writeData16(channel->off + HDAC_SDLVI, numBlocks - 1);
	addr = channel->bdlMem->physAddr;
	writeData32(channel->off + HDAC_SDBDPL, (UInt32) addr);
	writeData32(channel->off + HDAC_SDBDPU, (UInt32) (addr >> 32));
	if (channel->dmaPos && !(readData32(HDAC_DPIBLBASE) & 0x00000001)) {
		addr = mDmaPosMem->physAddr;
		writeData32(HDAC_DPIBLBASE, ((UInt32) addr & HDAC_DPLBASE_DPLBASE_MASK) | 0x00000001);
		writeData32(HDAC_DPIBUBASE, (UInt32) (addr >> 32));
	}
}

int VoodooHDADevice::bdlAlloc(Channel *channel)
{
	PcmDevice *pcmDevice = channel->pcmDevice;

	ASSERT(pcmDevice);
	ASSERT(pcmDevice->chanNumBlocks);

	channel->bdlMem = allocateDmaMemory(sizeof (BdlEntry) * pcmDevice->chanNumBlocks, "bdlMem", kIOMapWriteThruCache);
	if (!channel->bdlMem) {
		errorMsg("error: couldn't allocate bdl\n");
		return -1;
	}

	return 0;
}

/*******************************************************************************************/
/*******************************************************************************************/

int VoodooHDADevice::pcmAttach(PcmDevice *pcmDevice)
{
	ASSERT(pcmDevice);

	char buf[256];
	snprintf(buf, sizeof (buf), "HDA %s PCM #%d %s at cad %d nid %d",
			findCodecName(pcmDevice->funcGroup->codec), pcmDevice->index,
	//			 pcmDevice->digital ?"Digital" : "Analog",
			 (pcmDevice->digital == 3)?"DisplayPort":
			 ((pcmDevice->digital == 2)?"HDMI":
			  ((pcmDevice->digital)?"Digital":"Analog")),
			 pcmDevice->funcGroup->codec->cad, pcmDevice->funcGroup->nid);
	dumpMsg("pcmAttach: %s\n", buf);

  pcmDevice->chanSize = 262144; //HDA_BUFSZ_DEFAULT;
  pcmDevice->chanNumBlocks = 8; //HDA_BDL_DEFAULT;
  if (pcmDevice->digital >= 2) {
    // Для HDMI/DP на AMD увеличиваем число блоков для более частых прерываний
    pcmDevice->chanNumBlocks = pcmDevice->chanSize / HDA_BUFSZ_MIN; /* 4KB per entry */
  }

	dumpMsg("+--------------------------------------+\n");
	dumpMsg("| DUMPING PCM Playback/Record Channels |\n");
	dumpMsg("+--------------------------------------+\n");
	dumpPcmChannels(pcmDevice);
	dumpMsg("\n");
	dumpMsg("+-------------------------------+\n");
	dumpMsg("| DUMPING Playback/Record Paths |\n");
	dumpMsg("+-------------------------------+\n");
	dumpDac(pcmDevice);
	dumpAdc(pcmDevice);
	dumpMix(pcmDevice);
	dumpMsg("\n");
	dumpMsg("+-------------------------+\n");
	dumpMsg("| DUMPING Volume Controls |\n");
	dumpMsg("+-------------------------+\n");
	dumpCtls(pcmDevice, "Master Volume", SOUND_MASK_VOLUME);
	dumpCtls(pcmDevice, "PCM Volume", SOUND_MASK_PCM);
	dumpCtls(pcmDevice, "CD Volume", SOUND_MASK_CD);
	dumpCtls(pcmDevice, "Microphone Volume", SOUND_MASK_MIC);
	dumpCtls(pcmDevice, "Microphone2 Volume", SOUND_MASK_MONITOR);
	dumpCtls(pcmDevice, "Line-in Volume", SOUND_MASK_LINE);
	dumpCtls(pcmDevice, "Speaker/Beep Volume", SOUND_MASK_SPEAKER);
	dumpCtls(pcmDevice, "Recording Level", SOUND_MASK_RECLEV);
	dumpCtls(pcmDevice, "Input Mix Level", SOUND_MASK_IMIX);
	dumpCtls(pcmDevice, "Input Monitoring Level", SOUND_MASK_IGAIN);
	dumpCtls(pcmDevice, NULL, 0);
	dumpMsg("\n");

	dumpMsg("OSS mixer initialization...\n");
	
	if (audioCtlOssMixerInit(pcmDevice) != 0) {
		errorMsg("warning: mixer initialization failed\n");
	}
	
	//logMsg("VoodooHDADevice::mixerSetDefaults begin\n");
	UNLOCK(); // xxx
	//logMsg("VoodooHDADevice::mixerSetDefaults mid\n");
	mixerSetDefaults(pcmDevice);
	LOCK(); // xxx
	//logMsg("VoodooHDADevice::mixerSetDefaults end\n");

	dumpMsg("Registering PCM channels...\n");
	if (pcmDevice->playChanId >= 0)
		channelInit(pcmDevice, PCMDIR_PLAY); // mChannels[pcmDevice->playChanId]
	if (pcmDevice->recChanId >= 0)
		channelInit(pcmDevice, PCMDIR_REC); // mChannels[pcmDevice->recChanId]
	pcmDevice->registered = true;

	return 0;
}

//Создаем разделяемую область памяти, откуда будет брать информацию PrefPanel
void VoodooHDADevice::createPrefPanelMemoryBuf(FunctionGroup *funcGroup)
{

	//logMsg("VoodooHDADevice::createPrefPanelMemoryBuf\n");

	createPrefPanelStruct(funcGroup);

	//logMsg("VoodooHDADevice::createPrefPanelMemoryBuf mPrefPanelMemoryBuf = 0x%08X\n", mPrefPanelMemoryBuf);

	if(mPrefPanelMemoryBuf == 0) {
		//logMsg("VoodooHDADevice::createPrefPanelMemoryBuf allocate memory\n");
		//mPrefPanelMemoryBufSize = nSliderTabsCount*sizeof(sliders);
		mPrefPanelMemoryBufSize = SOUND_MIXER_NRDEVICES*sizeof(ChannelInfo);
		mPrefPanelMemoryBuf = (ChannelInfo*)allocMem(mPrefPanelMemoryBufSize);
		bzero(mPrefPanelMemoryBuf, mPrefPanelMemoryBufSize); 

		mPrefPanelMemoryBufLock = IOLockAlloc();
		mPrefPanelMemoryBufEnabled = false;
	}

	for(int i = 0; i < nSliderTabsCount; i++) {
		strlcpy(mPrefPanelMemoryBuf[i].name, sliderTabs[i].name, MAX_SLIDER_TAB_NAME_LENGTH);
		mPrefPanelMemoryBuf[i].numChannels = nSliderTabsCount;
		for(int j = 1; j < 25; j++) {
			if(sliderTabs[i].volSliders[j].enabled == 0) 
				continue;

			mPrefPanelMemoryBuf[i].mixerValues[j - 1].mixId = j;
			strlcpy(mPrefPanelMemoryBuf[i].mixerValues[j - 1].name, sliderTabs[i].volSliders[j].name, 32);
			mPrefPanelMemoryBuf[i].mixerValues[j - 1].enabled = 1;
			mPrefPanelMemoryBuf[i].mixerValues[j - 1].value = mMixerDefaults[j];
		}
		mPrefPanelMemoryBuf[i].mixerValues[24].mixId = 0;
		mPrefPanelMemoryBuf[i].mixerValues[24].enabled = true;
		mPrefPanelMemoryBuf[i].mixerValues[24].value = mMixerDefaults[0];
		mPrefPanelMemoryBuf[i].vectorize = vectorize;
		mPrefPanelMemoryBuf[i].noiseLevel = noiseLevel;
		mPrefPanelMemoryBuf[i].useStereo = useStereo;
		mPrefPanelMemoryBuf[i].StereoBase = StereoBase;
	}
}

//AutumnRain
//Создаем структуру в которой запомним какие объекты AudioControl каким регуляторам на панели PrefPanel соотвествуют
void VoodooHDADevice::createPrefPanelStruct(FunctionGroup *funcGroup)
{
	//logMsg("createPrefPanelStruct: codec %d have %d assocNum\n", funcGroup->codec->cad, funcGroup->audio.numAssocs);
	
	//Перебираем все ассоциации которые были созданы ранее
	for(int i = 0; i < funcGroup->audio.numAssocs; i++) {
		//Получаем ноду которая является главной в ассоциации - это, как правило, устройство к которому или от которого приходит сигнал
		nid_t mainNid = funcGroup->audio.assocs[i].pins[0];
		Widget *mainWidget = widgetGet(funcGroup, mainNid);
		if(mainWidget) {
			//logMsg("createPrefPanelStruct:    Assoc %d have main nid 0x%X %s\n", i, mainNid, mainWidget->name);
			//logMsg("createPrefPanelStruct:    ctrl = %d  ossmask = 0x%08X\n", mainWidget->pin.ctrl, mainWidget->ossmask); 
			 //В соответствии с названием устройства называем вкладку
			//catPinName(mainWidget); //->pin.config, sliderTabs[nSliderTabsCount].name, MAX_SLIDER_TAB_NAME_LENGTH);
			//sliderTabs[nSliderTabsCount].name = (char *)&mainWidget->name[5];
			for(int l = 0; l < MAX_SLIDER_TAB_NAME_LENGTH; l++)
				sliderTabs[nSliderTabsCount].name[l] = mainWidget->name[l+5];
		}
		AudioControl *control;
		UInt32 ossmask = 0;
		PcmDevice* pcmDevice = 0;
		PcmDevice* curPCMDevice = 0;
		char buf[255];
		//Теперь ищем OSS устройства которые влияют на сигнал проходящий по всем нодам текущей ассоциации
		for(int j = 0; (control = audioCtlEach(funcGroup, j)); j++) {
			if((control->enable == 0) || (control->widget->enable == 0))
				continue;
			
			if(control->widget->bindAssoc == i) {
				ossmask |= control->ossmask;
				//Slice - dangerous mode
				if(control->ossmask & SOUND_MASK_MONITOR)
					ossmask |= SOUND_MASK_MIC;
				
				//logMsg("createPrefPanelStruct:        audioControl %d ossmask = 0x%08lx\n", j, (long unsigned int)ossmask);
				
			}
			//Ищем PCM устройство к которому принадлежит OSS устройство
			for(int pcmDeviceIndex = 0; pcmDeviceIndex < funcGroup->audio.numPcmDevices; pcmDeviceIndex++) {
				curPCMDevice = &funcGroup->audio.pcmDevices[pcmDeviceIndex];
				if(curPCMDevice->playChanId >= 0 && mChannels[curPCMDevice->playChanId].assocNum == i)
					pcmDevice = curPCMDevice;
				if(curPCMDevice->recChanId >= 0 && mChannels[curPCMDevice->recChanId].assocNum == i)
					pcmDevice = curPCMDevice;
			}
		}
		//logMsg("createPrefPanelStruct:         ossdev %s, pcmDev = %d\n", audioCtlMixerMaskToString(ossmask, buf, sizeof(buf)), pcmDeviceNum);
		
		if(ossmask & SOUND_MASK_PCM)
			ossmask |= SOUND_MASK_IMIX;
		
		sliderTabs[nSliderTabsCount].pcmDevice = pcmDevice;
		//Создаем регуляторы на текущей вкладке
		for(int j = 0; j < 32; j++) {
			if(ossmask & (1 << j)) {
				//logMsg("%d (%s), ", j, audioCtlMixerMaskToString(1 << j, buf, sizeof(buf)));
				sliderTabs[nSliderTabsCount].volSliders[j].enabled = true;
				strlcpy(sliderTabs[nSliderTabsCount].volSliders[j].name, audioCtlMixerMaskToString(1 << j, buf, sizeof(buf)), 32);
				sliderTabs[nSliderTabsCount].volSliders[j].ossdev = j;
			}
		}
		//logMsg("\n");
		nSliderTabsCount++;
	}
}

//Считываем текущее настройки усиления и сохраняем их в разделяемой памяти
void VoodooHDADevice::updatePrefPanelMemoryBuf(void)
{

	//logMsg("VoodooHDADevice::updatePrefPanelMemoryBuf\n");

	for(int i = 0; i < nSliderTabsCount; i++) {

		if(sliderTabs[i].pcmDevice == 0) continue;

		for(int j = 1; j < 25; j++) {
			if(sliderTabs[i].volSliders[j].enabled == 0)
				continue;

			mPrefPanelMemoryBuf[i].mixerValues[j - 1].value = sliderTabs[i].pcmDevice->left[j];
		}
		mPrefPanelMemoryBuf[i].mixerValues[24].value = sliderTabs[i].pcmDevice->left[0];// mMixerDefaults[0];
	}
}

//Функция меняет значения усиления для регулятора
void VoodooHDADevice::changeSliderValue(UInt8 tabNum, UInt8 sliderNum, UInt8 newValue)
{
	//logMsg("change for Device (%d) ossSlider (%d) value to %d\n", tabNum, sliderNum, newValue);
	if(tabNum < nSliderTabsCount && sliderNum < SOUND_MIXER_NRDEVICES) {
		PcmDevice* _pcmDevice = sliderTabs[tabNum].pcmDevice;
		if(_pcmDevice)
			audioCtlOssMixerSet(_pcmDevice, sliderNum, newValue, newValue);
	}
}

//Slice
void VoodooHDADevice::setMath(UInt8 tabNum, UInt8 sliderNum, UInt8 newValue)
{
	VoodooHDAEngine *engine;
	engine = lookupEngine(tabNum);
	if (!engine || !engine->mChannel) return;
	UInt8 n, b;
	bool v = ((sliderNum & 1) == 1);
	bool s = ((sliderNum & 2) == 2);
	n = newValue & 0x0f;
	b = (newValue & 0xf0) >> 4;
	engine->mChannel->vectorize = v;
	engine->mChannel->useStereo = s;
	engine->mChannel->noiseLevel = n;
	engine->mChannel->StereoBase = b;
	
}

void VoodooHDADevice::freePrefPanelMemoryBuf(void)
{
	IOLockLock(mPrefPanelMemoryBufLock);
	IOLockFree(mPrefPanelMemoryBufLock);
	mPrefPanelMemoryBufEnabled = false;
	
	freeMem(mPrefPanelMemoryBuf);
	mPrefPanelMemoryBuf = 0;
}

void VoodooHDADevice::lockPrefPanelMemoryBuf()
{
	ASSERT(mPrefPanelMemoryBufLock);
	IOLockLock(mPrefPanelMemoryBufLock);
}

void VoodooHDADevice::unlockPrefPanelMemoryBuf()
{
	ASSERT(mPrefPanelMemoryBufLock);
	IOLockUnlock(mPrefPanelMemoryBufLock);
}

void VoodooHDADevice::lockExtMsgBuffer()
{
	ASSERT(mExtMessageLock);
	IOLockLock(mExtMessageLock);
}

void VoodooHDADevice::unlockExtMsgBuffer()
{
	ASSERT(mExtMessageLock);
	IOLockUnlock(mExtMessageLock);
}

void VoodooHDADevice::dumpExtMsg(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	bool lockExists;
	int length;
	
	lockExists = (!isInactive() && mExtMessageLock);
	if (lockExists)
		lockExtMsgBuffer(); // utilize message buffer lock for console logging as well
	
	//ASSERT(mExtMsgBufferPos < (mExtMsgBufferSize - 1));
	if (mExtMsgBufferPos != (mExtMsgBufferSize - 2)) {
		length = vsnprintf(mExtMsgBuffer + mExtMsgBufferPos, mExtMsgBufferSize - mExtMsgBufferPos,
						   format, args);
		if (length > 0)
			mExtMsgBufferPos += length;
		else if (length < 0)
			IOLog("warning: vsnprintf in dumpMsg failed\n");
	}
	
	if (lockExists)
		unlockExtMsgBuffer();
	
	va_end(args);
}

/* wtlaudio-port-20261220 build marker */
static const char wtlaudio_port_marker[] __attribute__((used)) = "wtlaudio-port-20261220";

/*
 * vhda-pm 3.7.5d2: idle power management of the Realtek codec (Linux snd_hda_codec power_save + alc_suspend/alc_resume
 * model; the Intel display codec and the controller are not touched).
 *   idle  (pmTimeout, no stream for idle_ms): output EAPD off, output pin ctl 0 (alc_auto_setup_eapd(false) +
 *         alc_shutup_pins()), depop delay, AFG D3, wait until the AFG reports D3.
 *   wake  (channelStart, unsolicited jack event, mic-LED action): the same sequence resume() runs after a codec reset:
 *         powerup() (AFG + all nodes D0), applyAppleALCWakeVerbs, audioCommit (amps, selectors, pin ctl, EAPD),
 *         mixerResume (OSS levels), switchInit/switchHandler, headphone coefficient init, mic LED.  Done before the
 *         stream is programmed.
 * An LED that is lit keeps the AFG in D0 (Linux gpio_led_power_filter: GPIO state is lost in D3).
 */
static inline UInt64 pmNowNs()
{
	UInt64 ns;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

void VoodooHDADevice::pmArm(UInt32 ms)
{
	if (mPmTimer)
		mPmTimer->setTimeoutMS(ms ? ms : 1);
}

void VoodooHDADevice::pmKick(UInt32 ms)
{
	pmArm(ms);
}

bool VoodooHDADevice::pmBusyLocked()
{
	if (mPmStarting > 0 || mLateProbing)
		return true;
	if (mMicLedMode && mMicLedState == 1)
		return true;
	for (int i = 0; i < mNumChannels; i++)
		if (mChannels[i].funcGroup && pmManaged(mChannels[i].funcGroup->codec) &&
				(mChannels[i].flags & HDAC_CHN_RUNNING))
			return true;
	return false;
}

/* verb + wait until the AFG reports the state (Linux snd_hda_sync_power_state); mLock held */
bool VoodooHDADevice::pmSetAfg(FunctionGroup *funcGroup, UInt32 state)
{
	nid_t cad = funcGroup->codec->cad;
	sendCommand(HDA_CMD_SET_POWER_STATE(cad, funcGroup->nid, state), cad);
	for (int i = 0; i < 100; i++) {
		UInt32 r = sendCommand(HDA_CMD_GET_POWER_STATE(cad, funcGroup->nid), cad);
		if (r != HDAC_INVALID && HDA_CMD_GET_POWER_STATE_ACT(r) == state)
			return true;
		IOSleep(1);
	}
	return false;
}

void VoodooHDADevice::pmEnterIdleLocked()
{
	if (mPmIdle || mPmSusp || (mSleepFix && mHwSuspended) || pmBusyLocked())
		return;
	bool all = true, any = false;
	for (int c = 0; c < HDAC_CODEC_MAX; c++) {
		Codec *codec = mCodecs[c];
		if (!pmManaged(codec))
			continue;
		for (int f = 0; f < codec->numFuncGroups; f++) {
			FunctionGroup *fg = &codec->funcGroups[f];
			if (fg->nodeType != HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO)
				continue;
			any = true;
			nid_t cad = codec->cad;
			for (int n = fg->startNode; n < fg->endNode; n++) {
				Widget *w = widgetGet(fg, n);
				if (!w || w->type != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX)
					continue;
				if (w->params.eapdBtl != HDAC_INVALID) {
					UInt32 val = w->params.eapdBtl & ~HDA_CMD_SET_EAPD_BTL_ENABLE_EAPD;
					if (fg->audio.quirks & HDA_QUIRK_EAPDINV)
						val ^= HDA_CMD_SET_EAPD_BTL_ENABLE_EAPD;
					sendCommand(HDA_CMD_SET_EAPD_BTL_ENABLE(cad, w->nid, val), cad);
				}
				if (w->pin.ctrl & HDA_CMD_SET_PIN_WIDGET_CTRL_OUT_ENABLE)
					sendCommand(HDA_CMD_SET_PIN_WIDGET_CTRL(cad, w->nid, 0), cad);
			}
		}
	}
	if (!any)
		return;
	IOSleep(gPmDepopMs);
	for (int c = 0; c < HDAC_CODEC_MAX; c++) {
		Codec *codec = mCodecs[c];
		if (!pmManaged(codec))
			continue;
		for (int f = 0; f < codec->numFuncGroups; f++) {
			FunctionGroup *fg = &codec->funcGroups[f];
			if (fg->nodeType == HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO && !pmSetAfg(fg, HDA_CMD_POWER_STATE_D3))
				all = false;
		}
	}
	mPmIdle = true;
	mPmNodesDown = false;
	mPmEntries++;
	if (!all) {	/* an AFG did not reach D3: undo, keep the driver in its stock state */
		mPmFails++;
		pmWakeLocked();
		gPmEnable = 0;
		IOLog("VoodooHDA PM: AFG did not report D3, idle power management switched off\n");
	}
}

/* unused (enable == 0) nodes to D3 while the AFG stays in D0; vendor/beep/power widgets and used pins are left alone */
void VoodooHDADevice::pmNodesDownLocked()
{
	for (int c = 0; c < HDAC_CODEC_MAX; c++) {
		Codec *codec = mCodecs[c];
		if (!pmManaged(codec))
			continue;
		for (int f = 0; f < codec->numFuncGroups; f++) {
			FunctionGroup *fg = &codec->funcGroups[f];
			if (fg->nodeType != HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO)
				continue;
			nid_t cad = codec->cad;
			for (int n = fg->startNode; n < fg->endNode; n++) {
				Widget *w = widgetGet(fg, n);
				if (!w || w->enable || !HDA_PARAM_AUDIO_WIDGET_CAP_POWER_CTRL(w->params.widgetCap))
					continue;
				int t = w->type;
				if (t == HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_PIN_COMPLEX) {
					if (HDA_CONFIG_DEFAULTCONF_CONNECTIVITY(w->pin.config) != 1 || n == 0x1a)
						continue;	/* only pins with no physical connection; 0x1a carries the mic LED VREF */
				} else if (t != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_AUDIO_OUTPUT && t != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_AUDIO_INPUT &&
						t != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_AUDIO_MIXER && t != HDA_PARAM_AUDIO_WIDGET_CAP_TYPE_AUDIO_SELECTOR)
					continue;
				sendCommand(HDA_CMD_SET_POWER_STATE(cad, n, HDA_CMD_POWER_STATE_D3), cad);
				mPmNodeCnt++;
			}
		}
	}
	mPmNodesDown = true;
}

void VoodooHDADevice::pmNodesUpLocked()
{
	for (int c = 0; c < HDAC_CODEC_MAX; c++) {
		Codec *codec = mCodecs[c];
		if (!pmManaged(codec))
			continue;
		for (int f = 0; f < codec->numFuncGroups; f++)
			if (codec->funcGroups[f].nodeType == HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO)
				powerup(&codec->funcGroups[f]);
	}
	mPmNodesDown = false;
}

/* mLock held on entry and exit (dropped around mixerResume, like resume()); mPmIdle is cleared first so a second
 * caller during that window does not run the sequence again */
void VoodooHDADevice::pmWakeLocked()
{
	mPmIdle = false;
	mPmWakeReq = false;
	mPmStarting++;	/* the timer must not idle again while the restore runs */
	mPmWakes++;
	for (int c = 0; c < HDAC_CODEC_MAX; c++) {
		Codec *codec = mCodecs[c];
		if (!pmManaged(codec))
			continue;
		for (int f = 0; f < codec->numFuncGroups; f++) {
			FunctionGroup *fg = &codec->funcGroups[f];
			if (fg->nodeType != HDA_PARAM_FCT_GRP_TYPE_NODE_TYPE_AUDIO)
				continue;
			if (!pmSetAfg(fg, HDA_CMD_POWER_STATE_D0))
				mPmFails++;
			powerup(fg);
			applyAppleALCWakeVerbs(fg);
			audioCommit(fg);
			UNLOCK();
			for (int i = 0; i < fg->audio.numPcmDevices; i++)
				mixerResume(&fg->audio.pcmDevices[i]);
			LOCK();
			switchInit(fg);
			if (fg->mSwitchEnable)
				switchHandler(fg, false);
		}
	}
	mPmNodesDown = false;
	mRtkHpDone = false;	/* x3i: ALC236/256 headphone coefficients are redone (analogJackPoll, lateprobe builds) */
	if (mLateProbeMode)
		analogJackPoll();
	if (mMicLedMode)
		mMicLedDirty = !micLedWrite(mMicLedMode, mMicLedState);
	mPmLastNs = pmNowNs();
	mPmStarting--;
}

/* channelStart(), mLock held: true = mPmStarting was raised and pmStreamEndLocked(.., true) must drop it */
bool VoodooHDADevice::pmStreamBeginLocked(Channel *channel)
{
	if (!channel->funcGroup || !pmManaged(channel->funcGroup->codec) || (!gPmEnable && !mPmIdle))
		return false;
	mPmStarting++;
	if (mPmIdle)
		pmWakeLocked();
	mPmLastNs = pmNowNs();
	return true;
}

void VoodooHDADevice::pmStreamEndLocked(Channel *channel, bool starting)
{
	if (starting) {
		mPmStarting--;
		if (gPmEnable >= 2 && !mPmNodesDown)
			pmNodesDownLocked();
		return;
	}
	/* channelStop() */
	if (channel->funcGroup && pmManaged(channel->funcGroup->codec) && gPmEnable > 0) {
		mPmLastNs = pmNowNs();
		pmArm(gPmIdleMs);
	}
}

__attribute__((visibility("hidden")))
void VoodooHDADevice::pmTimeout(OSObject *owner, IOTimerEventSource *source)
{
	VoodooHDADevice *d = OSDynamicCast(VoodooHDADevice, owner);
	if (!d)
		return;
	d->lock(__FUNCTION__);
	if (d->mPmSusp || (d->mSleepFix && d->mHwSuspended)) {
		d->unlock(__FUNCTION__);
		return;
	}
	if (d->mPmIdle) {
		if (d->mPmWakeReq || !gPmEnable)
			d->pmWakeLocked();
	} else if (!gPmEnable) {
		if (d->mPmNodesDown)
			d->pmNodesUpLocked();
	} else if (d->pmBusyLocked()) {
		d->mPmLastNs = pmNowNs();
		source->setTimeoutMS(gPmIdleMs);
	} else {
		UInt64 idle = (UInt64)gPmIdleMs * 1000000ULL, el = pmNowNs() - d->mPmLastNs;
		if (el < idle)
			source->setTimeoutMS((UInt32)((idle - el) / 1000000ULL) + 1);
		else
			d->pmEnterIdleLocked();
	}
	d->unlock(__FUNCTION__);
}

void VoodooHDADevice::pmStatus(char *buf, size_t len)
{
	snprintf(buf, len, "enable %d idle_ms %d state %s entries %u wakes %u fails %u nodes_d3 %u nodes_down %d",
			(int)gPmEnable, (int)gPmIdleMs, mPmIdle ? "D3" : "D0", (unsigned)mPmEntries, (unsigned)mPmWakes,
			(unsigned)mPmFails, (unsigned)mPmNodeCnt, (int)mPmNodesDown);
}

static int pmSysctlEnable(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int val = gPmEnable;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL && val >= 0 && val <= 2) {
		gPmEnable = val;
		if (gPmDev)
			gPmDev->pmKick(val ? gPmIdleMs : 1);	/* 0: the timer wakes a sleeping codec */
	}
	(void)arg1; (void)arg2;
	return err;
}

static int pmSysctlIdle(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	int val = gPmIdleMs;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err == 0 && req->newptr != USER_ADDR_NULL && val >= 500 && val <= 600000)
		gPmIdleMs = val;
	(void)arg1; (void)arg2;
	return err;
}

static int pmSysctlStatus(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	char buf[160];
	buf[0] = 0;
	if (gPmDev)
		gPmDev->pmStatus(buf, sizeof buf);
	(void)arg1; (void)arg2;
	return sysctl_handle_string(oidp, buf, sizeof buf, req);
}

static int gPmVersion = 3;	/* 3.7.5d3 (2 = 3.7.5d2) */

SYSCTL_NODE(_debug, OID_AUTO, vhda_pm, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "VoodooHDA idle codec power management");
SYSCTL_PROC(_debug_vhda_pm, OID_AUTO, enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, pmSysctlEnable, "I",
		"0 = off (default), 1 = AFG D3 after idle_ms without a stream, 2 = also unused widgets D3 while awake");
SYSCTL_PROC(_debug_vhda_pm, OID_AUTO, idle_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, pmSysctlIdle, "I",
		"idle time before the codec goes to D3, 500..600000 ms (default 3000)");
SYSCTL_PROC(_debug_vhda_pm, OID_AUTO, status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, pmSysctlStatus, "A",
		"codec power state and counters");
SYSCTL_INT(_debug_vhda_pm, OID_AUTO, version, CTLFLAG_RD | CTLFLAG_LOCKED, &gPmVersion, 0, "vhda-pm build (3 = 3.7.5d3, 2 = 3.7.5d2)");

static bool gPmSysctlRegistered = false;

void VoodooHDADevice::pmSysctlRegister()
{
	if (gPmSysctlRegistered)
		return;
	gPmDev = this;
	sysctl_register_oid(&sysctl__debug_vhda_pm);
	sysctl_register_oid(&sysctl__debug_vhda_pm_enable);
	sysctl_register_oid(&sysctl__debug_vhda_pm_idle_ms);
	sysctl_register_oid(&sysctl__debug_vhda_pm_status);
	sysctl_register_oid(&sysctl__debug_vhda_pm_version);
	gPmSysctlRegistered = true;
}

void VoodooHDADevice::pmSysctlUnregister()
{
	if (!gPmSysctlRegistered)
		return;
	gPmEnable = 0;
	gPmDev = NULL;
	sysctl_unregister_oid(&sysctl__debug_vhda_pm_version);
	sysctl_unregister_oid(&sysctl__debug_vhda_pm_status);
	sysctl_unregister_oid(&sysctl__debug_vhda_pm_idle_ms);
	sysctl_unregister_oid(&sysctl__debug_vhda_pm_enable);
	sysctl_unregister_oid(&sysctl__debug_vhda_pm);
	gPmSysctlRegistered = false;
}
