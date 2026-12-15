//
//  kern_rad_hdmi.hpp
//  WhateverGreen
//
//  HDMI display power state tracking for AMDRadeonX6000Framebuffer (radhdmipwr).
//
//  Copyright © 2026 vit9696. All rights reserved.
//

#ifndef kern_rad_hdmi_hpp
#define kern_rad_hdmi_hpp

#include <Headers/kern_patcher.hpp>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSMetaClass.h>

/**
 *  Many HDMI displays keep pin 18 (+5V) and HPD asserted while soft-powered off, so the
 *  EDID stays readable and AMDRadeonX6000Framebuffer never sees a disconnect. The driver
 *  then keeps the dead link configured, retries DDC/HDCP/AGDC I2C transfers for seconds
 *  (stalling the GPU work loop), and often leaves the display black once it is powered back
 *  on (e.g. its HDMI 2.0 scrambling state is lost until the link is retrained).
 *
 *  When enabled with radhdmipwr, the power state of connected HDMI displays is polled via
 *  VESA DDC/CI (VCP 0xD6, Power Mode):
 *  - When another display is online (or in radhdmipwr=2), a display reporting power off is
 *    detached through the driver's own hot plug path (marked ignored for link detection) and
 *    re-attached the same way once it reports power on.
 *  - When it is the last online display in radhdmipwr=1, the link stays attached while off
 *    so macOS does not drop to zero displays, and is run through a brief hot plug relink
 *    once the display reports power on again.
 *  - An HDMI display already powered off at boot is hidden from its first link detection and
 *    probed asynchronously with DDC/CI, so it is never published to WindowServer just to be
 *    detached later (which causes a display reconfiguration and a brief black flash). If the
 *    probe does not clearly report power off, the link is shown normally.
 *  Failing HDCP and AGDC I2C transfers are additionally rate limited.
 *
 *  Only exported AMDRadeonX6000Framebuffer methods are used: link state comes from AmdLink,
 *  DDC/CI traffic goes through the AmdHdcpProxy I2C methods of the link (the same path the
 *  driver uses for HDCP), and every object is type checked through its OSMetaClass.
 *  No structure offsets or vtable indices are hardcoded.
 */
class RADHdmiPower {
public:
	/**
	 *  radhdmipwr boot argument values
	 */
	enum Mode : uint32_t {
		ModeDisabled         = 0,
		ModeKeepLastDisplay  = 1,
		ModeAllowLastDisplay = 2,
	};

	/**
	 *  Parse boot arguments
	 */
	void init();

	/**
	 *  @return true if radhdmipwr was requested and is supported on this system
	 */
	bool isEnabled() const { return mode != ModeDisabled; }

	/**
	 *  Resolve symbols and install the hooks in AMDRadeonX6000Framebuffer
	 *
	 *  @param patcher KernelPatcher instance
	 *  @param index   kinfo handle
	 *  @param address kinfo load address
	 *  @param size    kinfo memory size
	 */
	void processFramebuffer(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size);

private:
	/**
	 *  Private self instance for callbacks
	 */
	static RADHdmiPower *callback;

	/**
	 *  Limits
	 */
	static constexpr uint32_t MaxLinks = 8;
	static constexpr uint32_t MaxFramebuffers = 8;
	static constexpr uint32_t MaxHdcpProxies = 8;

	/**
	 *  AmdLinkAttribute value that controls AmdLink::isIgnored().
	 *  An ignored link is reported as disconnected by AmdLink::detectLink().
	 */
	static constexpr uint32_t LinkAttributeIgnore = 2;

	/**
	 *  DC signal_type value for HDMI type A, as returned by AmdLink::getConnectedSignal().
	 */
	static constexpr uint32_t SignalTypeHdmi = 0x4;

	/**
	 *  AmdFbDetectReason passed for a hot plug event.
	 */
	static constexpr uint32_t DetectReasonHotplug = 1;

	/**
	 *  DDC/CI 8-bit I2C addresses
	 */
	static constexpr uint32_t DdcCiWriteAddress = 0x6E;
	static constexpr uint32_t DdcCiReadAddress  = 0x6F;

	/**
	 *  Timings in milliseconds
	 */
	static constexpr uint32_t BootGraceMs      = 10000;
	static constexpr uint32_t WakeGraceMs      = 4000;
	static constexpr uint32_t PollIntervalMs   = 1000;
	static constexpr uint32_t MccsReadDelayMs  = 50;
	static constexpr uint32_t ConfirmDelayMs   = 150;
	static constexpr uint32_t FastProbeMs      = 150;
	static constexpr uint32_t RelinkHoldMs     = 1500;
	static constexpr uint32_t BootProbeTimeoutMs = 2000;
	static constexpr uint64_t SettleMs         = 8000;
	static constexpr uint64_t BreakerWindowMs  = 300;
	static constexpr uint64_t BreakerTripMs    = 1500;
	static constexpr uint32_t BreakerThreshold = 3;

	/**
	 *  Consecutive off results required before a display is considered powered off.
	 *  A checksum-validated VCP 0xD6 off reply only needs one quick re-check, whereas
	 *  bare I2C NACKs require an extra retry to tolerate transient bus contention.
	 */
	static constexpr uint32_t ExplicitOffConfirmCount = 2;
	static constexpr uint32_t NoResponseConfirmCount  = 3;

	/**
	 *  Links that never answered DDC/CI (dummy plugs, displays with DDC/CI disabled) are only
	 *  probed once a minute after a few failed attempts, as every failed transfer is logged.
	 */
	static constexpr uint32_t DdcProbeFailureLimit = 3;
	static constexpr uint64_t DdcProbeBackoffMs    = 60000;

	/**
	 *  DDC/CI power mode poll results
	 */
	enum class PowerMode {
		On,
		Off,
		NoResponse,
		Invalid
	};

	/**
	 *  Tracked AmdLink state
	 */
	struct TrackedLink {
		void *link {nullptr};
		void *hdcpProxy {nullptr};
		bool hdcpProxyMissing {false};
		uint32_t hpdSource {0};
		bool isHdmi {false};
		bool online {false};
		bool poweredOff {false};
		bool forcedOffline {false};
		bool mccsVerified {false};
		bool bootHideTried {false};
		bool bootProbe {false};
		bool bootHidden {false};
		bool bootProbeConfirmed {false};
		bool pendingRead {false};
		uint32_t offStreak {0};
		uint32_t probeFailures {0};
		uint64_t nextProbeMs {0};
		uint64_t settleUntilMs {0};
		uint64_t relinkAtMs {0};
		uint64_t bootProbeDeadlineMs {0};
		uint64_t bootNextProbeMs {0};
	};

	/**
	 *  Tracked framebuffer power state
	 */
	struct TrackedFramebuffer {
		void *framebuffer {nullptr};
		uint32_t powerState {0};
	};

	/**
	 *  I2C failure rate limiter
	 */
	struct Breaker {
		void *owner {nullptr};
		uint32_t failCount {0};
		uint64_t windowStartMs {0};
		uint64_t untilMs {0};
	};

	/**
	 *  Current mode
	 */
	Mode mode {ModeDisabled};

	/**
	 *  Set once all symbols are solved and all hooks are installed
	 */
	bool active {false};

	/**
	 *  Protects all mutable runtime state shared across the interrupt work loop,
	 *  display detection, HDCP, AGDC, and power management threads.
	 *  Never held while calling into the driver, scheduling timers, or logging.
	 */
	IOSimpleLock *stateLock {nullptr};

	/**
	 *  Captured driver objects
	 */
	void *controller {nullptr};
	bool multipleControllers {false};
	bool controllerSleeping {false};
	void *interruptManager {nullptr};
	IOTimerEventSource *pollTimer {nullptr};
	uint64_t timerDeadlineMs {0};

	/**
	 *  Timestamps
	 */
	uint64_t startMs {0};
	uint64_t wakeGraceUntilMs {0};
	bool allFramebuffersAsleep {false};

	/**
	 *  Tracked state
	 */
	TrackedLink links[MaxLinks] {};
	TrackedFramebuffer framebuffers[MaxFramebuffers] {};
	Breaker hdcpBreakers[MaxHdcpProxies] {};
	Breaker agdcBreaker {};

	/**
	 *  Solved AMDRadeonX6000Framebuffer symbols
	 */
	using t_LinkGetU32 = uint32_t (*)(const void *link);
	using t_LinkGetBool = bool (*)(const void *link);
	using t_LinkGetAttribute = IOReturn (*)(void *link, uint32_t attribute, unsigned long *value);
	using t_LinkSetAttribute = IOReturn (*)(void *link, uint32_t attribute, unsigned long value);
	using t_ControllerGetNumLinks = uint8_t (*)(const void *controller);
	using t_ControllerGetLink = void *(*)(const void *controller, uint8_t index);
	using t_ControllerGetHdcpProxy = void *(*)(const void *controller, uint32_t index);

	t_LinkGetU32 orgLinkGetLinkIndex {nullptr};
	t_LinkGetU32 orgLinkGetHpdSource {nullptr};
	t_LinkGetU32 orgLinkGetConnectedSignal {nullptr};
	t_LinkGetBool orgLinkGetHpdState {nullptr};
	t_LinkGetBool orgLinkIsConnected {nullptr};
	t_LinkGetBool orgLinkIsIgnored {nullptr};
	t_LinkGetAttribute orgLinkGetAttribute {nullptr};
	t_LinkSetAttribute orgLinkSetAttribute {nullptr};
	t_ControllerGetNumLinks orgControllerGetNumLinks {nullptr};
	t_ControllerGetLink orgControllerGetLink {nullptr};
	t_ControllerGetHdcpProxy orgControllerGetHdcpProxy {nullptr};
	const OSMetaClass *linkMetaClass {nullptr};
	const OSMetaClass *controllerMetaClass {nullptr};
	const OSMetaClass *hdcpProxyMetaClass {nullptr};

	/**
	 *  Original hooked functions
	 */
	mach_vm_address_t orgControllerCreateHdcpServices {};
	mach_vm_address_t orgStartInterrupts {};
	mach_vm_address_t orgSleepInterrupts {};
	mach_vm_address_t orgWakeInterrupts {};
	mach_vm_address_t orgHandleHotPlug {};
	mach_vm_address_t orgDetectLink {};
	mach_vm_address_t orgDoPowerStateChange {};
	mach_vm_address_t orgAgdcI2cTransferHelper {};
	mach_vm_address_t orgHdcpI2cReadBytes {};
	mach_vm_address_t orgHdcpI2cWriteBytes {};

	/**
	 *  Wrapped AMDRadeonX6000Framebuffer methods
	 */
	static IOReturn wrapControllerCreateHdcpServices(void *controller);
	static IOReturn wrapStartInterrupts(void *manager, IOWorkLoop *workLoop);
	static void wrapSleepInterrupts(void *manager);
	static void wrapWakeInterrupts(void *manager);
	static void wrapHandleHotPlug(void *manager, uint32_t hpdSource, uint32_t reason);
	static int32_t wrapDetectLink(void *link, uint32_t reason, void *status);
	static IOReturn wrapDoPowerStateChange(void *framebuffer, uint32_t state);
	static IOReturn wrapAgdcI2cTransferHelper(void *agdc, void *request, uint32_t operation);
	static IOReturn wrapHdcpI2cReadBytes(void *proxy, uint32_t address, uint8_t offset, uint8_t *buffer, uint32_t length, bool useOffset);
	static IOReturn wrapHdcpI2cWriteBytes(void *proxy, uint32_t address, uint8_t offset, uint8_t *buffer, uint32_t length, bool useOffset);

	/**
	 *  Poll timer action
	 */
	static void onPollTimer(OSObject *owner, IOTimerEventSource *sender);

	/**
	 *  Helpers
	 */
	static uint64_t nowMs();
	static bool isInstanceOf(const void *object, const OSMetaClass *metaClass);
	void *hdcpProxyFor(uint32_t linkIndex, void *link);
	IOReturn sendPowerModeRequest(uint32_t linkIndex, void *link);
	PowerMode readPowerModeReply(uint32_t linkIndex, void *link, uint8_t &value);
	bool anyFramebufferAwakeLocked() const;
	uint32_t countOtherOnlineLinksLocked(uint32_t linkIndex) const;
	uint32_t countPendingBootLinksLocked(uint32_t linkIndex) const;
	void scheduleNextPoll(uint32_t delayMs);
	static void resetDdcStateLocked(TrackedLink &lk);
	static bool recordProbeFailureLocked(TrackedLink &lk, uint64_t now);
	void resetBreakersLocked();
	void setLinkOffline(uint32_t linkIndex, bool offline, uint64_t relinkAtMs = 0);
	void pollBootProbe(uint64_t t, uint32_t &nextDelayMs);
	void poll();
	Breaker *hdcpBreakerForLocked(void *proxy);
	static bool breakerAllowsLocked(const Breaker &breaker, uint64_t now);
	static bool breakerRecordLocked(Breaker &breaker, IOReturn result, uint64_t now);
};

#endif /* kern_rad_hdmi_hpp */
