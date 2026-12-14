//
//  kern_rad_hdmi.cpp
//  WhateverGreen
//
//  HDMI display power state tracking for AMDRadeonX6000Framebuffer (radhdmipwr).
//
//  Copyright © 2026 vit9696. All rights reserved.
//

#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <kern/clock.h>

#include "kern_rad_hdmi.hpp"

RADHdmiPower *RADHdmiPower::callback;

void RADHdmiPower::init() {
	callback = this;

	uint32_t value = ModeDisabled;
	if (!PE_parse_boot_argn("radhdmipwr", &value, sizeof(value)) || value == ModeDisabled)
		return;

	if (value > ModeAllowLastDisplay) {
		SYSLOG("rad", "radhdmipwr: unsupported value %u, ignoring", value);
		return;
	}

	// The AmdLink, AmdRadeonController and AmdHdcpProxy interfaces were verified against macOS 26 only.
	if (getKernelVersion() != KernelVersion::Tahoe) {
		SYSLOG("rad", "radhdmipwr: only supported on macOS 26, ignoring");
		return;
	}

	stateLock = IOSimpleLockAlloc();
	if (!stateLock) {
		SYSLOG("rad", "radhdmipwr: failed to allocate lock");
		return;
	}

	mode = static_cast<Mode>(value);
	DBGLOG("rad", "radhdmipwr: enabled in mode %u", value);
}

void RADHdmiPower::processFramebuffer(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	if (!isEnabled())
		return;

	KernelPatcher::SolveRequest solveRequests[] {
		{"__ZNK22AMDRadeonX6000_AmdLink12getLinkIndexEv", orgLinkGetLinkIndex},
		{"__ZNK22AMDRadeonX6000_AmdLink12getHpdSourceEv", orgLinkGetHpdSource},
		{"__ZNK22AMDRadeonX6000_AmdLink18getConnectedSignalEv", orgLinkGetConnectedSignal},
		{"__ZNK22AMDRadeonX6000_AmdLink11getHpdStateEv", orgLinkGetHpdState},
		{"__ZNK22AMDRadeonX6000_AmdLink11isConnectedEv", orgLinkIsConnected},
		{"__ZNK22AMDRadeonX6000_AmdLink9isIgnoredEv", orgLinkIsIgnored},
		{"__ZN22AMDRadeonX6000_AmdLink12getAttributeE16AmdLinkAttributePm", orgLinkGetAttribute},
		{"__ZN22AMDRadeonX6000_AmdLink12setAttributeE16AmdLinkAttributem", orgLinkSetAttribute},
		{"__ZNK34AMDRadeonX6000_AmdRadeonController11getNumLinksEv", orgControllerGetNumLinks},
		{"__ZNK34AMDRadeonX6000_AmdRadeonController7getLinkEh", orgControllerGetLink},
		{"__ZNK34AMDRadeonX6000_AmdRadeonController12getHdcpProxyEj", orgControllerGetHdcpProxy},
		{"__ZN22AMDRadeonX6000_AmdLink10gMetaClassE", linkMetaClass},
		{"__ZN34AMDRadeonX6000_AmdRadeonController10gMetaClassE", controllerMetaClass},
		{"__ZN27AMDRadeonX6000_AmdHdcpProxy10gMetaClassE", hdcpProxyMetaClass},
	};

	if (!patcher.solveMultiple(index, solveRequests, address, size)) {
		SYSLOG("rad", "radhdmipwr: failed to solve AMDRadeonX6000Framebuffer symbols, disabling");
		patcher.clearError();
		mode = ModeDisabled;
		return;
	}

	KernelPatcher::RouteRequest requests[] {
		{"__ZN34AMDRadeonX6000_AmdRadeonController18createHdcpServicesEv", wrapControllerCreateHdcpServices, orgControllerCreateHdcpServices},
		{"__ZN34AMDRadeonX6000_AmdInterruptManager15startInterruptsEP10IOWorkLoop", wrapStartInterrupts, orgStartInterrupts},
		{"__ZN34AMDRadeonX6000_AmdInterruptManager13handleHotPlugE13hpd_source_id17AmdFbDetectReason", wrapHandleHotPlug, orgHandleHotPlug},
		{"__ZN22AMDRadeonX6000_AmdLink10detectLinkE17AmdFbDetectReasonP18DetectedLinkStatus", wrapDetectLink, orgDetectLink},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer18doPowerStateChangeENS_15AmdFbPowerStateE", wrapDoPowerStateChange, orgDoPowerStateChange},
		{"__ZN30AMDRadeonX6000_AmdAgdcServices17i2cTransferHelperEP21AGDCStreamAccessI2C_tNS_18i2cHelperOperationE", wrapAgdcI2cTransferHelper, orgAgdcI2cTransferHelper},
		{"__ZN27AMDRadeonX6000_AmdHdcpProxy12i2cReadBytesEjhPhjb", wrapHdcpI2cReadBytes, orgHdcpI2cReadBytes},
		{"__ZN27AMDRadeonX6000_AmdHdcpProxy13i2cWriteBytesEjhPhjb", wrapHdcpI2cWriteBytes, orgHdcpI2cWriteBytes},
	};

	// Wrappers pass everything through until active is set, so a partial failure is harmless.
	if (!patcher.routeMultiple(index, requests, address, size)) {
		SYSLOG("rad", "radhdmipwr: failed to route AMDRadeonX6000Framebuffer methods, disabling");
		patcher.clearError();
		mode = ModeDisabled;
		return;
	}

	active = true;
	DBGLOG("rad", "radhdmipwr: hooks installed");
}

uint64_t RADHdmiPower::nowMs() {
	uint64_t abstime = 0, ns = 0;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns / 1000000ULL;
}

bool RADHdmiPower::isInstanceOf(const void *object, const OSMetaClass *metaClass) {
	return object && metaClass &&
		OSMetaClassBase::safeMetaCast(static_cast<const OSMetaClassBase *>(object), metaClass) != nullptr;
}

void *RADHdmiPower::hdcpProxyFor(TrackedLink &lk) {
	if (lk.hdcpProxy || lk.hdcpProxyMissing)
		return lk.hdcpProxy;

	if (!controller || multipleControllers)
		return nullptr;

	// The controller creates one HDCP proxy per link, indexed the same way as its links.
	uint32_t count = orgControllerGetNumLinks(controller);
	for (uint32_t i = 0; i < count; i++) {
		if (orgControllerGetLink(controller, static_cast<uint8_t>(i)) != lk.link)
			continue;
		void *proxy = orgControllerGetHdcpProxy(controller, i);
		if (isInstanceOf(proxy, hdcpProxyMetaClass))
			lk.hdcpProxy = proxy;
		break;
	}

	if (!lk.hdcpProxy) {
		lk.hdcpProxyMissing = true;
		SYSLOG("rad", "radhdmipwr: no HDCP proxy for link %u, not polling it", orgLinkGetLinkIndex(lk.link));
	}

	return lk.hdcpProxy;
}

IOReturn RADHdmiPower::sendPowerModeRequest(TrackedLink &lk) {
	auto proxy = hdcpProxyFor(lk);
	if (!proxy)
		return kIOReturnNotReady;

	// VESA DDC/CI Get VCP Feature 0xD6 (Power Mode). The request is sent now and the reply is
	// read on the next timer tick, so the GPU work loop is never blocked waiting for the display.
	uint8_t request[5] {0x51, 0x82, 0x01, 0xD6, 0x00};
	request[4] = static_cast<uint8_t>(DdcCiWriteAddress ^ request[0] ^ request[1] ^ request[2] ^ request[3]);

	// Call the original directly, our own transfers must not trip the HDCP breaker.
	return FunctionCast(wrapHdcpI2cWriteBytes, orgHdcpI2cWriteBytes)(proxy, DdcCiWriteAddress, 0, request, sizeof(request), false);
}

RADHdmiPower::PowerMode RADHdmiPower::readPowerModeReply(TrackedLink &lk, uint8_t &value) {
	auto proxy = hdcpProxyFor(lk);
	if (!proxy)
		return PowerMode::NoResponse;

	uint8_t reply[12] {};
	if (FunctionCast(wrapHdcpI2cReadBytes, orgHdcpI2cReadBytes)(proxy, DdcCiReadAddress, 0, reply, sizeof(reply), false) != kIOReturnSuccess)
		return PowerMode::NoResponse;

	// VCP Feature Reply: 6E 88 02 <result> D6 <type> <max hi> <max lo> <cur hi> <cur lo> <checksum>
	if (reply[0] != DdcCiWriteAddress || reply[1] != 0x88 || reply[2] != 0x02 || reply[3] != 0x00 || reply[4] != 0xD6)
		return PowerMode::Invalid;

	// The checksum covers the virtual host address 0x50 and all preceding reply bytes.
	uint8_t checksum = 0x50;
	for (size_t i = 0; i < 10; i++)
		checksum ^= reply[i];
	if (checksum != reply[10])
		return PowerMode::Invalid;

	value = reply[9];
	if (value == 0x01)
		return PowerMode::On;
	if (value == 0x04 || value == 0x05)
		return PowerMode::Off;
	return PowerMode::Invalid;
}

bool RADHdmiPower::anyFramebufferAwakeLocked() const {
	bool tracked = false;
	for (auto &fb : framebuffers) {
		if (!fb.framebuffer)
			continue;
		tracked = true;
		if (fb.powerState >= 2)
			return true;
	}
	// Before the first power state change assume the displays are awake.
	return !tracked;
}

uint32_t RADHdmiPower::countOtherOnlineLinks(uint32_t linkIndex) const {
	uint32_t count = 0;
	for (uint32_t i = 0; i < MaxLinks; i++)
		if (i != linkIndex && links[i].link && links[i].online)
			count++;
	return count;
}

void RADHdmiPower::scheduleNextPoll(uint32_t delayMs) {
	if (pollTimer)
		pollTimer->setTimeoutMS(delayMs);
}

void RADHdmiPower::resetDdcState(TrackedLink &lk) {
	lk.mccsVerified = false;
	lk.offStreak = 0;
	lk.pendingRead = false;
	lk.probeFailures = 0;
	lk.nextProbeMs = 0;
}

void RADHdmiPower::recordProbeFailure(TrackedLink &lk, uint32_t linkIndex, uint64_t now) {
	// Displays which answered before are handled by the power off logic instead.
	if (lk.mccsVerified)
		return;
	if (++lk.probeFailures >= DdcProbeFailureLimit) {
		lk.probeFailures = 0;
		lk.nextProbeMs = now + DdcProbeBackoffMs;
		DBGLOG("rad", "radhdmipwr: link %u does not answer DDC/CI, probing it once a minute", linkIndex);
	}
}

void RADHdmiPower::resetBreakers() {
	IOSimpleLockLock(stateLock);
	for (auto &breaker : hdcpBreakers) {
		breaker.failCount = 0;
		breaker.windowStartMs = 0;
		breaker.untilMs = 0;
	}
	agdcBreaker.failCount = 0;
	agdcBreaker.windowStartMs = 0;
	agdcBreaker.untilMs = 0;
	IOSimpleLockUnlock(stateLock);
}

void RADHdmiPower::setLinkOffline(uint32_t linkIndex, bool offline) {
	auto &lk = links[linkIndex];
	lk.forcedOffline = offline;
	lk.offStreak = 0;
	lk.pendingRead = false;
	// Do not let failures from the powered off period block link training and HDCP on reattach.
	if (!offline)
		resetBreakers();
	// Let the driver run its regular hot plug handling, our detectLink wrapper does the rest.
	FunctionCast(wrapHandleHotPlug, orgHandleHotPlug)(interruptManager, lk.hpdSource, DetectReasonHotplug);
}

void RADHdmiPower::poll() {
	// Runs on the interrupt manager work loop with its gate closed, serialised with hot plug handling.
	if (!active || !interruptManager || multipleControllers)
		return;

	uint64_t t = nowMs();
	IOSimpleLockLock(stateLock);
	bool awake = anyFramebufferAwakeLocked();
	uint64_t graceUntilMs = wakeGraceUntilMs;
	IOSimpleLockUnlock(stateLock);

	if (!controller || t < startMs + BootGraceMs || t < graceUntilMs) {
		scheduleNextPoll(PollIntervalMs);
		return;
	}

	// Do not interfere while macOS itself has put all displays to sleep.
	if (!awake) {
		for (auto &lk : links) {
			lk.offStreak = 0;
			lk.pendingRead = false;
		}
		scheduleNextPoll(PollIntervalMs);
		return;
	}

	uint32_t nextDelayMs = PollIntervalMs;

	for (uint32_t i = 0; i < MaxLinks; i++) {
		auto &lk = links[i];
		// Never poll a link without a display, only connected ones and the ones we detached.
		if (!lk.link || !lk.isHdmi || (!lk.online && !lk.forcedOffline))
			continue;

		// HPD dropped while detached, i.e. the cable was unplugged. The driver already treats the
		// link as disconnected, so hand it back and let the next HPD pulse be handled natively.
		if (lk.forcedOffline && !orgLinkGetHpdState(lk.link)) {
			SYSLOG("rad", "radhdmipwr: link %u HPD deasserted while detached, releasing", i);
			lk.forcedOffline = false;
			resetDdcState(lk);
			continue;
		}

		if (t < lk.nextProbeMs)
			continue;

		bool considerOff = false;

		if (!lk.pendingRead) {
			IOReturn ret = sendPowerModeRequest(lk);
			if (ret == kIOReturnSuccess) {
				lk.pendingRead = true;
				nextDelayMs = min(nextDelayMs, MccsReadDelayMs);
				continue;
			}
			// A display whose controller is fully off does not ACK the request at all.
			// Only trust that for displays which answered DDC/CI before.
			if (!lk.forcedOffline)
				DBGLOG("rad", "radhdmipwr: link %u request failed 0x%x, verified %d", i, ret, lk.mccsVerified);
			considerOff = lk.mccsVerified;
			recordProbeFailure(lk, i, t);
		} else {
			lk.pendingRead = false;
			uint8_t value = 0;
			auto power = readPowerModeReply(lk, value);
			if (power == PowerMode::On || power == PowerMode::Off)
				lk.probeFailures = 0;
			else
				recordProbeFailure(lk, i, t);

			if (power == PowerMode::On) {
				if (!lk.mccsVerified) {
					lk.mccsVerified = true;
					DBGLOG("rad", "radhdmipwr: link %u answers DDC/CI power mode", i);
				}
				lk.offStreak = 0;
				if (lk.forcedOffline) {
					SYSLOG("rad", "radhdmipwr: link %u display powered on, attaching", i);
					setLinkOffline(i, false);
				}
			} else if (power == PowerMode::Off || (power == PowerMode::NoResponse && lk.mccsVerified)) {
				if (power == PowerMode::Off)
					lk.mccsVerified = true;
				if (!lk.forcedOffline)
					DBGLOG("rad", "radhdmipwr: link %u power mode %u value 0x%02X", i, static_cast<uint32_t>(power), value);
				considerOff = true;
			}
			// Malformed replies are treated as transient and retried at the next interval.
		}

		if (!considerOff || lk.forcedOffline)
			continue;

		// Require two consecutive off results to avoid reacting to a single glitch.
		if (++lk.offStreak < 2) {
			nextDelayMs = min(nextDelayMs, ConfirmDelayMs);
			continue;
		}

		uint32_t others = countOtherOnlineLinks(i);
		if (others > 0 || mode == ModeAllowLastDisplay) {
			SYSLOG("rad", "radhdmipwr: link %u display powered off, detaching (%u other displays)", i, others);
			setLinkOffline(i, true);
		} else {
			DBGLOG("rad", "radhdmipwr: link %u is the last online display, keeping it", i);
			lk.offStreak = 0;
		}
	}

	scheduleNextPoll(nextDelayMs);
}

void RADHdmiPower::onPollTimer(OSObject *, IOTimerEventSource *) {
	callback->poll();
}

RADHdmiPower::Breaker *RADHdmiPower::hdcpBreakerForLocked(void *proxy) {
	Breaker *freeSlot = nullptr;
	for (auto &breaker : hdcpBreakers) {
		if (breaker.owner == proxy)
			return &breaker;
		if (!breaker.owner && !freeSlot)
			freeSlot = &breaker;
	}
	if (!freeSlot) {
		freeSlot = &hdcpBreakers[(reinterpret_cast<uintptr_t>(proxy) >> 4) % MaxHdcpProxies];
		*freeSlot = {};
	}
	freeSlot->owner = proxy;
	return freeSlot;
}

bool RADHdmiPower::breakerAllows(Breaker &breaker) {
	uint64_t t = nowMs();
	IOSimpleLockLock(stateLock);
	bool allowed = breaker.untilMs == 0 || t >= breaker.untilMs;
	IOSimpleLockUnlock(stateLock);
	return allowed;
}

void RADHdmiPower::breakerRecord(Breaker &breaker, IOReturn result, const char *name) {
	uint64_t t = nowMs();
	bool tripped = false;

	IOSimpleLockLock(stateLock);
	if (result == kIOReturnSuccess) {
		breaker.failCount = 0;
	} else if (t - breaker.windowStartMs > BreakerWindowMs) {
		breaker.windowStartMs = t;
		breaker.failCount = 1;
	} else if (++breaker.failCount >= BreakerThreshold) {
		breaker.untilMs = t + BreakerTripMs;
		breaker.failCount = 0;
		tripped = true;
	}
	IOSimpleLockUnlock(stateLock);

	if (tripped) {
		DBGLOG("rad", "radhdmipwr: %s I2C failing (0x%x), pausing for %llu ms", name, result, BreakerTripMs);
	}
}

IOReturn RADHdmiPower::wrapControllerCreateHdcpServices(void *controller) {
	IOReturn ret = FunctionCast(wrapControllerCreateHdcpServices, callback->orgControllerCreateHdcpServices)(controller);
	if (ret != kIOReturnSuccess || !callback->active)
		return ret;

	if (!isInstanceOf(controller, callback->controllerMetaClass)) {
		SYSLOG("rad", "radhdmipwr: unexpected controller object, display polling disabled");
		callback->multipleControllers = true;
		return ret;
	}

	if (!callback->controller) {
		callback->controller = controller;
	} else if (callback->controller != controller && !callback->multipleControllers) {
		// Link indices and HPD sources are per controller, keep things simple and safe.
		callback->multipleControllers = true;
		SYSLOG("rad", "radhdmipwr: multiple AMD display controllers found, display polling disabled");
	}
	return ret;
}

IOReturn RADHdmiPower::wrapStartInterrupts(void *manager, IOWorkLoop *workLoop) {
	IOReturn ret = FunctionCast(wrapStartInterrupts, callback->orgStartInterrupts)(manager, workLoop);
	if (ret != kIOReturnSuccess || !callback->active || !workLoop || callback->pollTimer)
		return ret;

	// The action runs with the work loop gate closed, serialised with the driver's hot plug handling.
	auto timer = IOTimerEventSource::timerEventSource(workLoop, onPollTimer);
	if (!timer || workLoop->addEventSource(timer) != kIOReturnSuccess) {
		SYSLOG("rad", "radhdmipwr: failed to attach poll timer");
		OSSafeReleaseNULL(timer);
		return ret;
	}

	callback->interruptManager = manager;
	callback->pollTimer = timer;
	callback->startMs = nowMs();
	timer->setTimeoutMS(BootGraceMs);
	DBGLOG("rad", "radhdmipwr: poll timer started");
	return ret;
}

void RADHdmiPower::wrapHandleHotPlug(void *manager, uint32_t hpdSource, uint32_t reason) {
	// A real HPD pulse for a detached link usually means the display was powered on, probe it now.
	if (callback->active) {
		for (auto &lk : callback->links) {
			if (lk.link && lk.isHdmi && lk.forcedOffline && lk.hpdSource == hpdSource) {
				lk.pendingRead = false;
				callback->scheduleNextPoll(FastProbeMs);
				break;
			}
		}
	}

	FunctionCast(wrapHandleHotPlug, callback->orgHandleHotPlug)(manager, hpdSource, reason);
}

int32_t RADHdmiPower::wrapDetectLink(void *link, uint32_t reason, void *status) {
	auto org = FunctionCast(wrapDetectLink, callback->orgDetectLink);
	if (!callback->active || !isInstanceOf(link, callback->linkMetaClass))
		return org(link, reason, status);

	// getAttribute fails on links that are not initialised yet.
	unsigned long ignored = 0;
	if (callback->orgLinkGetAttribute(link, LinkAttributeIgnore, &ignored) != kIOReturnSuccess)
		return org(link, reason, status);

	uint32_t linkIndex = callback->orgLinkGetLinkIndex(link);
	if (linkIndex >= MaxLinks)
		return org(link, reason, status);

	auto &lk = callback->links[linkIndex];
	if (lk.link != link) {
		lk = {};
		lk.link = link;
	}
	lk.hpdSource = callback->orgLinkGetHpdSource(link);

	if (lk.forcedOffline && !ignored) {
		// Report the link as disconnected by ignoring it for the duration of the detection.
		if (callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 1) != kIOReturnSuccess ||
			!callback->orgLinkIsIgnored(link)) {
			SYSLOG("rad", "radhdmipwr: link %u cannot be ignored, disabling", linkIndex);
			callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 0);
			callback->active = false;
			for (auto &tracked : callback->links)
				tracked.forcedOffline = false;
			return org(link, reason, status);
		}

		int32_t ret = org(link, reason, status);
		callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 0);
		lk.online = false;
		return ret;
	}

	int32_t ret = org(link, reason, status);
	lk.online = callback->orgLinkIsConnected(link);
	if (lk.online) {
		bool isHdmi = callback->orgLinkGetConnectedSignal(link) == SignalTypeHdmi;
		if (isHdmi != lk.isHdmi) {
			lk.isHdmi = isHdmi;
			resetDdcState(lk);
			if (isHdmi)
				DBGLOG("rad", "radhdmipwr: tracking HDMI display on link %u hpd %u", linkIndex, lk.hpdSource);
		}
	} else {
		// A real disconnect, the next display on this connector may not support DDC/CI at all.
		resetDdcState(lk);
	}
	return ret;
}

IOReturn RADHdmiPower::wrapDoPowerStateChange(void *framebuffer, uint32_t state) {
	IOReturn ret = FunctionCast(wrapDoPowerStateChange, callback->orgDoPowerStateChange)(framebuffer, state);
	if (!callback->active || !framebuffer)
		return ret;

	uint64_t t = nowMs();
	IOSimpleLockLock(callback->stateLock);

	bool wasAwake = callback->anyFramebufferAwakeLocked();

	TrackedFramebuffer *slot = nullptr;
	for (auto &fb : callback->framebuffers) {
		if (fb.framebuffer == framebuffer) {
			slot = &fb;
			break;
		}
		if (!fb.framebuffer && !slot)
			slot = &fb;
	}
	if (slot) {
		slot->framebuffer = framebuffer;
		slot->powerState = state;
	}

	// Give the displays time to settle after a wake before polling them again.
	bool isAwake = callback->anyFramebufferAwakeLocked();
	if (!isAwake) {
		callback->allFramebuffersAsleep = true;
	} else if (!wasAwake || callback->allFramebuffersAsleep) {
		callback->allFramebuffersAsleep = false;
		callback->wakeGraceUntilMs = t + WakeGraceMs;
	}

	IOSimpleLockUnlock(callback->stateLock);
	return ret;
}

IOReturn RADHdmiPower::wrapAgdcI2cTransferHelper(void *agdc, void *request, uint32_t operation) {
	auto org = FunctionCast(wrapAgdcI2cTransferHelper, callback->orgAgdcI2cTransferHelper);
	if (!callback->active)
		return org(agdc, request, operation);

	if (!callback->breakerAllows(callback->agdcBreaker))
		return kIOReturnNotResponding;

	IOReturn ret = org(agdc, request, operation);
	callback->breakerRecord(callback->agdcBreaker, ret, "AGDC");
	return ret;
}

IOReturn RADHdmiPower::wrapHdcpI2cReadBytes(void *proxy, uint32_t address, uint8_t offset, uint8_t *buffer, uint32_t length, bool useOffset) {
	auto org = FunctionCast(wrapHdcpI2cReadBytes, callback->orgHdcpI2cReadBytes);
	if (!callback->active)
		return org(proxy, address, offset, buffer, length, useOffset);

	IOSimpleLockLock(callback->stateLock);
	auto breaker = callback->hdcpBreakerForLocked(proxy);
	IOSimpleLockUnlock(callback->stateLock);

	if (!callback->breakerAllows(*breaker))
		return kIOReturnNotResponding;

	IOReturn ret = org(proxy, address, offset, buffer, length, useOffset);
	callback->breakerRecord(*breaker, ret, "HDCP");
	return ret;
}

IOReturn RADHdmiPower::wrapHdcpI2cWriteBytes(void *proxy, uint32_t address, uint8_t offset, uint8_t *buffer, uint32_t length, bool useOffset) {
	auto org = FunctionCast(wrapHdcpI2cWriteBytes, callback->orgHdcpI2cWriteBytes);
	if (!callback->active)
		return org(proxy, address, offset, buffer, length, useOffset);

	IOSimpleLockLock(callback->stateLock);
	auto breaker = callback->hdcpBreakerForLocked(proxy);
	IOSimpleLockUnlock(callback->stateLock);

	if (!callback->breakerAllows(*breaker))
		return kIOReturnNotResponding;

	IOReturn ret = org(proxy, address, offset, buffer, length, useOffset);
	callback->breakerRecord(*breaker, ret, "HDCP");
	return ret;
}
