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

	// The AmdLink, AmdRadeonController, AmdInterruptManager and AmdHdcpProxy interfaces
	// were verified against macOS 26 only.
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
		{"__ZN34AMDRadeonX6000_AmdInterruptManager15sleepInterruptsEv", wrapSleepInterrupts, orgSleepInterrupts},
		{"__ZN34AMDRadeonX6000_AmdInterruptManager14wakeInterruptsEv", wrapWakeInterrupts, orgWakeInterrupts},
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

	IOSimpleLockLock(stateLock);
	active = true;
	IOSimpleLockUnlock(stateLock);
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

void *RADHdmiPower::hdcpProxyFor(uint32_t linkIndex, void *link) {
	void *cachedProxy = nullptr;
	void *ctrl = nullptr;
	bool missing = false;
	bool multi = false;

	IOSimpleLockLock(stateLock);
	auto &lk = links[linkIndex];
	if (lk.link == link) {
		cachedProxy = lk.hdcpProxy;
		missing = lk.hdcpProxyMissing;
	}
	ctrl = controller;
	multi = multipleControllers;
	IOSimpleLockUnlock(stateLock);

	if (cachedProxy || missing)
		return cachedProxy;
	if (!ctrl || multi)
		return nullptr;

	// The controller creates one HDCP proxy per link, indexed the same way as its links.
	void *found = nullptr;
	uint32_t count = orgControllerGetNumLinks(ctrl);
	for (uint32_t i = 0; i < count; i++) {
		if (orgControllerGetLink(ctrl, static_cast<uint8_t>(i)) != link)
			continue;
		void *proxy = orgControllerGetHdcpProxy(ctrl, i);
		if (isInstanceOf(proxy, hdcpProxyMetaClass))
			found = proxy;
		break;
	}

	bool logMissing = false;
	IOSimpleLockLock(stateLock);
	if (lk.link == link) {
		if (found) {
			lk.hdcpProxy = found;
		} else if (!lk.hdcpProxyMissing) {
			lk.hdcpProxyMissing = true;
			logMissing = true;
		}
	}
	IOSimpleLockUnlock(stateLock);

	if (logMissing)
		SYSLOG("rad", "radhdmipwr: no HDCP proxy for link %u, not polling it", linkIndex);

	return found;
}

IOReturn RADHdmiPower::sendPowerModeRequest(uint32_t linkIndex, void *link) {
	auto proxy = hdcpProxyFor(linkIndex, link);
	if (!proxy)
		return kIOReturnNotReady;

	// VESA DDC/CI Get VCP Feature 0xD6 (Power Mode). The request is sent now and the reply is
	// read on the next timer tick, so the GPU work loop is never blocked waiting for the display.
	uint8_t request[5] {0x51, 0x82, 0x01, 0xD6, 0x00};
	request[4] = static_cast<uint8_t>(DdcCiWriteAddress ^ request[0] ^ request[1] ^ request[2] ^ request[3]);

	// Call the original directly, our own transfers must not trip the HDCP breaker.
	return FunctionCast(wrapHdcpI2cWriteBytes, orgHdcpI2cWriteBytes)(proxy, DdcCiWriteAddress, 0, request, sizeof(request), false);
}

RADHdmiPower::PowerMode RADHdmiPower::readPowerModeReply(uint32_t linkIndex, void *link, uint8_t &value) {
	auto proxy = hdcpProxyFor(linkIndex, link);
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

uint32_t RADHdmiPower::countOtherOnlineLinksLocked(uint32_t linkIndex) const {
	uint32_t count = 0;
	for (uint32_t i = 0; i < MaxLinks; i++)
		if (i != linkIndex && links[i].link && links[i].online && !links[i].forcedOffline)
			count++;
	return count;
}

uint32_t RADHdmiPower::countPendingBootLinksLocked(uint32_t linkIndex) const {
	uint32_t count = 0;
	for (uint32_t i = 0; i < MaxLinks; i++)
		if (i != linkIndex && links[i].link && links[i].bootProbe && !links[i].bootProbeConfirmed)
			count++;
	return count;
}

void RADHdmiPower::scheduleNextPoll(uint32_t delayMs) {
	uint64_t now = nowMs();
	uint64_t target = now + delayMs;

	IOSimpleLockLock(stateLock);
	// Never move an already scheduled, earlier wakeup further out. This can happen when a
	// second link enters boot hidden detection while another link is awaiting its DDC reply.
	if (timerDeadlineMs != 0 && timerDeadlineMs > now && timerDeadlineMs <= target) {
		IOSimpleLockUnlock(stateLock);
		return;
	}
	timerDeadlineMs = target;
	IOSimpleLockUnlock(stateLock);

	for (uint32_t tries = 0; tries < 4; tries++) {
		uint64_t wakeAt = 0;
		IOTimerEventSource *timer = nullptr;
		IOSimpleLockLock(stateLock);
		if (active && !multipleControllers && !controllerSleeping && pollTimer) {
			wakeAt = timerDeadlineMs;
			timer = pollTimer;
		}
		IOSimpleLockUnlock(stateLock);
		if (!timer)
			return;

		uint64_t n = nowMs();
		uint64_t wait = wakeAt > n ? wakeAt - n : 1;
		if (wait > 0xFFFFFFFFULL)
			wait = 0xFFFFFFFFULL;
		timer->setTimeoutMS(static_cast<uint32_t>(wait));

		IOSimpleLockLock(stateLock);
		bool unchanged = timerDeadlineMs == wakeAt;
		IOSimpleLockUnlock(stateLock);
		if (unchanged)
			break;
	}
}

void RADHdmiPower::resetDdcStateLocked(TrackedLink &lk) {
	lk.poweredOff = false;
	lk.mccsVerified = false;
	lk.bootProbe = false;
	lk.bootHidden = false;
	lk.bootProbeConfirmed = false;
	lk.bootProbeDeadlineMs = 0;
	lk.bootNextProbeMs = 0;
	lk.offStreak = 0;
	lk.pendingRead = false;
	lk.probeFailures = 0;
	lk.nextProbeMs = 0;
}

bool RADHdmiPower::recordProbeFailureLocked(TrackedLink &lk, uint64_t now) {
	// Displays which answered before are handled by the power off logic instead.
	if (lk.mccsVerified)
		return false;
	if (++lk.probeFailures >= DdcProbeFailureLimit) {
		lk.probeFailures = 0;
		lk.nextProbeMs = now + DdcProbeBackoffMs;
		return true;
	}
	return false;
}

void RADHdmiPower::resetBreakersLocked() {
	for (auto &breaker : hdcpBreakers) {
		breaker.failCount = 0;
		breaker.windowStartMs = 0;
		breaker.untilMs = 0;
	}
	agdcBreaker.failCount = 0;
	agdcBreaker.windowStartMs = 0;
	agdcBreaker.untilMs = 0;
}

void RADHdmiPower::setLinkOffline(uint32_t linkIndex, bool offline, uint64_t relinkAtMs) {
	void *mgr = nullptr;
	uint32_t hpdSource = 0;

	IOSimpleLockLock(stateLock);
	if (active && !multipleControllers && !controllerSleeping) {
		auto &lk = links[linkIndex];
		lk.forcedOffline = offline;
		lk.relinkAtMs = offline ? relinkAtMs : 0;
		lk.offStreak = 0;
		lk.pendingRead = false;
		// Do not let failures from the powered off period block link training and HDCP on reattach.
		if (!offline)
			resetBreakersLocked();
		mgr = interruptManager;
		hpdSource = lk.hpdSource;
	}
	IOSimpleLockUnlock(stateLock);

	// Let the driver run its regular hot plug handling, our detectLink wrapper does the rest.
	if (mgr)
		FunctionCast(wrapHandleHotPlug, orgHandleHotPlug)(mgr, hpdSource, DetectReasonHotplug);
}

void RADHdmiPower::pollBootProbe(uint64_t t, uint32_t &nextDelayMs) {
	for (uint32_t i = 0; i < MaxLinks; i++) {
		auto &lk = links[i];
		void *link = nullptr;
		bool confirmed = false;
		bool pendingRead = false;
		uint64_t deadlineMs = 0;
		uint64_t nextProbeMs = 0;

		IOSimpleLockLock(stateLock);
		if (lk.link && lk.bootProbe && lk.bootHidden) {
			link = lk.link;
			confirmed = lk.bootProbeConfirmed;
			pendingRead = lk.pendingRead;
			deadlineMs = lk.bootProbeDeadlineMs;
			nextProbeMs = lk.bootNextProbeMs;
		}
		IOSimpleLockUnlock(stateLock);

		if (!link)
			continue;

		// Cable unplugged or HPD pulsed while hidden: hand the link back for native handling.
		if (!orgLinkGetHpdState(link)) {
			bool released = false;
			IOSimpleLockLock(stateLock);
			if (lk.link == link && lk.bootProbe) {
				lk.forcedOffline = false;
				resetDdcStateLocked(lk);
				released = true;
			}
			IOSimpleLockUnlock(stateLock);
			if (released)
				SYSLOG("rad", "radhdmipwr: link %u HPD deasserted while hidden, releasing", i);
			continue;
		}

		if (confirmed) {
			// Confirmed powered off at boot: keep watching it until boot grace ends, so a display
			// that finishes bringing up after our first probe still gets attached in time.
			if (!pendingRead) {
				if (nextProbeMs != 0 && t < nextProbeMs) {
					nextDelayMs = min(nextDelayMs, static_cast<uint32_t>(nextProbeMs - t));
					continue;
				}
				IOReturn ret = sendPowerModeRequest(i, link);
				bool scheduled = false;
				IOSimpleLockLock(stateLock);
				if (lk.link == link && lk.bootProbe && lk.bootProbeConfirmed) {
					if (ret == kIOReturnSuccess) {
						lk.pendingRead = true;
						lk.bootNextProbeMs = 0;
						scheduled = true;
					} else {
						lk.bootNextProbeMs = t + PollIntervalMs;
					}
				}
				IOSimpleLockUnlock(stateLock);
				nextDelayMs = min(nextDelayMs, scheduled ? MccsReadDelayMs : PollIntervalMs);
			} else {
				uint8_t value = 0;
				auto power = readPowerModeReply(i, link, value);
				bool attach = false;
				IOSimpleLockLock(stateLock);
				if (lk.link == link && lk.bootProbe && lk.bootProbeConfirmed) {
					lk.pendingRead = false;
					lk.bootNextProbeMs = t + PollIntervalMs;
					if (power == PowerMode::On) {
						lk.bootProbe = false;
						lk.bootHidden = false;
						lk.bootProbeConfirmed = false;
						lk.bootProbeDeadlineMs = 0;
						lk.bootNextProbeMs = 0;
						lk.mccsVerified = true;
						lk.offStreak = 0;
						lk.forcedOffline = false;
						attach = true;
					}
				}
				IOSimpleLockUnlock(stateLock);
				if (attach) {
					SYSLOG("rad", "radhdmipwr: link %u display powered on, attaching", i);
					setLinkOffline(i, false);
				}
				nextDelayMs = min(nextDelayMs, PollIntervalMs);
			}
			continue;
		}

		if (!pendingRead) {
			if (nextProbeMs != 0 && t < nextProbeMs) {
				nextDelayMs = min(nextDelayMs, static_cast<uint32_t>(nextProbeMs - t));
				continue;
			}
			if (deadlineMs != 0 && t >= deadlineMs) {
				bool attach = false;
				IOSimpleLockLock(stateLock);
				if (lk.link == link && lk.bootProbe && !lk.bootProbeConfirmed) {
					lk.bootProbe = false;
					lk.bootHidden = false;
					lk.bootProbeDeadlineMs = 0;
					lk.bootNextProbeMs = 0;
					lk.offStreak = 0;
					lk.pendingRead = false;
					lk.poweredOff = lk.mccsVerified;
					lk.forcedOffline = false;
					attach = true;
				}
				IOSimpleLockUnlock(stateLock);
				if (attach) {
					SYSLOG("rad", "radhdmipwr: link %u boot DDC/CI probe timed out, showing link", i);
					setLinkOffline(i, false);
				}
				continue;
			}

			IOReturn ret = sendPowerModeRequest(i, link);
			bool scheduled = false;
			IOSimpleLockLock(stateLock);
			if (lk.link == link && lk.bootProbe && !lk.bootProbeConfirmed) {
				if (lk.bootProbeDeadlineMs == 0)
					lk.bootProbeDeadlineMs = t + BootProbeTimeoutMs;
				if (ret == kIOReturnSuccess) {
					lk.pendingRead = true;
					lk.bootNextProbeMs = 0;
					scheduled = true;
				} else {
					lk.bootNextProbeMs = t + FastProbeMs;
				}
			}
			IOSimpleLockUnlock(stateLock);
			nextDelayMs = min(nextDelayMs, scheduled ? MccsReadDelayMs : FastProbeMs);
			continue;
		}

		uint8_t value = 0;
		auto power = readPowerModeReply(i, link, value);
		bool attach = false;
		bool hiddenConfirmed = false;
		bool timedOut = false;
		IOSimpleLockLock(stateLock);
		if (lk.link == link && lk.bootProbe && !lk.bootProbeConfirmed) {
			lk.pendingRead = false;
			if (power == PowerMode::On) {
				lk.bootProbe = false;
				lk.bootHidden = false;
				lk.bootProbeDeadlineMs = 0;
				lk.bootNextProbeMs = 0;
				lk.mccsVerified = true;
				lk.offStreak = 0;
				lk.forcedOffline = false;
				attach = true;
			} else if (power == PowerMode::Off) {
				lk.mccsVerified = true;
				if (++lk.offStreak >= ExplicitOffConfirmCount) {
					lk.offStreak = 0;
					uint32_t others = countOtherOnlineLinksLocked(i);
					uint32_t pendingOthers = countPendingBootLinksLocked(i);
					if (others > 0 || mode == ModeAllowLastDisplay ||
						(mode == ModeKeepLastDisplay && pendingOthers > 0)) {
						lk.bootProbeConfirmed = true;
						lk.poweredOff = false;
						lk.bootNextProbeMs = t + PollIntervalMs;
						hiddenConfirmed = true;
					} else {
						// Last detected display while off: keep probing briefly in case another
						// display is still pending; the deadline below will show it otherwise.
						lk.bootNextProbeMs = t + ConfirmDelayMs;
					}
				} else {
					lk.bootNextProbeMs = t + ConfirmDelayMs;
				}
			} else {
				lk.offStreak = 0;
				if (lk.bootProbeDeadlineMs != 0 && t >= lk.bootProbeDeadlineMs) {
					lk.bootProbe = false;
					lk.bootHidden = false;
					lk.bootProbeDeadlineMs = 0;
					lk.bootNextProbeMs = 0;
					lk.poweredOff = lk.mccsVerified;
					lk.forcedOffline = false;
					attach = true;
					timedOut = true;
				} else {
					lk.bootNextProbeMs = t + ConfirmDelayMs;
				}
			}
		}
		IOSimpleLockUnlock(stateLock);

		if (attach) {
			if (timedOut)
				SYSLOG("rad", "radhdmipwr: link %u boot DDC/CI probe timed out, showing link", i);
			else
				SYSLOG("rad", "radhdmipwr: link %u display powered on, attaching", i);
			setLinkOffline(i, false);
		} else if (hiddenConfirmed) {
			SYSLOG("rad", "radhdmipwr: link %u display powered off at boot, hiding", i);
			nextDelayMs = min(nextDelayMs, PollIntervalMs);
		} else {
			// First off reply needs one quick re-check; malformed/missing replies are retried fast.
			nextDelayMs = min(nextDelayMs, ConfirmDelayMs);
		}
	}
}

void RADHdmiPower::poll() {
	// Runs on the interrupt manager work loop with its gate closed, serialised with hot plug handling.
	uint64_t t = nowMs();

	IOSimpleLockLock(stateLock);
	if (timerDeadlineMs != 0 && timerDeadlineMs <= t + 1)
		timerDeadlineMs = 0;
	bool canRun = active && interruptManager && !multipleControllers && !controllerSleeping;
	bool hasController = controller != nullptr;
	uint64_t bootDoneMs = startMs + BootGraceMs;
	bool awake = anyFramebufferAwakeLocked();
	uint64_t graceUntilMs = wakeGraceUntilMs;
	IOSimpleLockUnlock(stateLock);

	if (!canRun)
		return;

	if (!hasController) {
		scheduleNextPoll(PollIntervalMs);
		return;
	}

	uint32_t nextDelayMs = PollIntervalMs;

	if (t < bootDoneMs) {
		pollBootProbe(t, nextDelayMs);
		scheduleNextPoll(nextDelayMs);
		return;
	}

	// Boot grace is over: hand confirmed hidden links to the regular detached polling loop.
	// Probes started near the end of the boot window may run until their own deadline.
	bool anyUnconfirmedProbe = false;
	for (uint32_t i = 0; i < MaxLinks; i++) {
		auto &lk = links[i];
		bool attach = false;
		IOSimpleLockLock(stateLock);
		if (lk.link && lk.bootProbe) {
			if (lk.bootProbeConfirmed && lk.bootHidden && lk.forcedOffline) {
				lk.bootProbe = false;
				lk.bootHidden = false;
				lk.bootProbeConfirmed = false;
				lk.bootProbeDeadlineMs = 0;
				lk.bootNextProbeMs = 0;
				lk.pendingRead = false;
			} else if (!lk.bootProbeConfirmed &&
				(lk.bootProbeDeadlineMs == 0 || t < lk.bootProbeDeadlineMs)) {
				anyUnconfirmedProbe = true;
			} else {
				lk.bootProbe = false;
				lk.bootHidden = false;
				lk.bootProbeConfirmed = false;
				lk.bootProbeDeadlineMs = 0;
				lk.bootNextProbeMs = 0;
				lk.pendingRead = false;
				lk.offStreak = 0;
				lk.poweredOff = lk.mccsVerified;
				lk.forcedOffline = false;
				attach = true;
			}
		}
		IOSimpleLockUnlock(stateLock);
		if (attach) {
			SYSLOG("rad", "radhdmipwr: link %u boot probe unfinished, showing link", i);
			setLinkOffline(i, false);
		}
	}

	if (anyUnconfirmedProbe) {
		pollBootProbe(t, nextDelayMs);
		scheduleNextPoll(nextDelayMs);
		return;
	}

	// Phase 1: Finish pending single-display relinks first. They must complete even if the
	// display was the only one and every framebuffer went offline together with it.
	for (uint32_t i = 0; i < MaxLinks; i++) {
		auto &lk = links[i];
		void *link = nullptr;
		uint64_t relinkAtMs = 0;

		IOSimpleLockLock(stateLock);
		if (lk.link && lk.forcedOffline && lk.relinkAtMs != 0) {
			link = lk.link;
			relinkAtMs = lk.relinkAtMs;
		}
		IOSimpleLockUnlock(stateLock);

		if (!link)
			continue;

		if (!orgLinkGetHpdState(link)) {
			// The cable was unplugged meanwhile, let the next HPD pulse be handled natively.
			bool released = false;
			IOSimpleLockLock(stateLock);
			if (lk.link == link && lk.forcedOffline) {
				lk.forcedOffline = false;
				lk.relinkAtMs = 0;
				resetDdcStateLocked(lk);
				released = true;
			}
			IOSimpleLockUnlock(stateLock);
			if (released)
				SYSLOG("rad", "radhdmipwr: link %u HPD deasserted during relink, releasing", i);
		} else if (t >= relinkAtMs) {
			SYSLOG("rad", "radhdmipwr: link %u reattaching", i);
			setLinkOffline(i, false);
		} else {
			nextDelayMs = min(nextDelayMs, static_cast<uint32_t>(relinkAtMs - t));
		}
	}

	if (t < graceUntilMs) {
		IOSimpleLockLock(stateLock);
		for (auto &lk : links) {
			if (lk.relinkAtMs == 0)
				lk.pendingRead = false;
		}
		IOSimpleLockUnlock(stateLock);
		scheduleNextPoll(nextDelayMs);
		return;
	}

	// While macOS itself has put all displays to sleep, never mark online displays as powered off,
	// and preserve poweredOff so a display that stayed off across display sleep still relinks.
	// Links that we already detached (forcedOffline) are still checked below so radhdmipwr=2
	// can re-attach a single display when it powers back on.
	if (!awake) {
		IOSimpleLockLock(stateLock);
		for (auto &lk : links) {
			if (!lk.forcedOffline) {
				lk.offStreak = 0;
				lk.pendingRead = false;
			}
		}
		IOSimpleLockUnlock(stateLock);
	}

	// Phase 2: Poll HDMI links. Detached links (forcedOffline without a pending relink) are
	// polled for power on even when !awake; online links are only polled while awake.
	for (uint32_t i = 0; i < MaxLinks; i++) {
		auto &lk = links[i];
		void *link = nullptr;
		bool forcedOffline = false;
		bool poweredOff = false;
		bool pendingRead = false;

		IOSimpleLockLock(stateLock);
		if (lk.link && lk.isHdmi && lk.relinkAtMs == 0) {
			bool pollDetached = lk.forcedOffline;
			bool pollOnline = awake && lk.online && !lk.forcedOffline && t >= lk.settleUntilMs;
			if ((pollDetached || pollOnline) && t >= lk.nextProbeMs) {
				link = lk.link;
				forcedOffline = lk.forcedOffline;
				poweredOff = lk.poweredOff;
				pendingRead = lk.pendingRead;
			}
		}
		IOSimpleLockUnlock(stateLock);

		if (!link)
			continue;

		// HPD dropped while detached, i.e. the cable was unplugged or the display pulsed HPD on
		// power on. The driver already treats the link as disconnected, so hand it back and let
		// the next HPD pulse be handled natively.
		if (forcedOffline && !orgLinkGetHpdState(link)) {
			bool released = false;
			IOSimpleLockLock(stateLock);
			if (lk.link == link && lk.forcedOffline && lk.relinkAtMs == 0) {
				lk.forcedOffline = false;
				resetDdcStateLocked(lk);
				released = true;
			}
			IOSimpleLockUnlock(stateLock);
			if (released)
				SYSLOG("rad", "radhdmipwr: link %u HPD deasserted while detached, releasing", i);
			continue;
		}

		bool off = false;
		bool explicitOff = false;
		bool needAttach = false;
		bool needRelink = false;
		bool logVerified = false;
		bool logBackoff = false;

		if (!pendingRead) {
			IOReturn ret = sendPowerModeRequest(i, link);
			if (ret == kIOReturnSuccess) {
				bool scheduled = false;
				IOSimpleLockLock(stateLock);
				if (lk.link == link && lk.forcedOffline == forcedOffline) {
					lk.pendingRead = true;
					scheduled = true;
				}
				IOSimpleLockUnlock(stateLock);
				if (scheduled)
					nextDelayMs = min(nextDelayMs, MccsReadDelayMs);
				continue;
			}

			// A display whose controller is fully off does not ACK the request at all.
			// Only trust that for displays which answered DDC/CI before.
			IOSimpleLockLock(stateLock);
			if (lk.link == link && lk.forcedOffline == forcedOffline) {
				off = lk.mccsVerified;
				logBackoff = recordProbeFailureLocked(lk, t);
			}
			IOSimpleLockUnlock(stateLock);

			if (!forcedOffline && !poweredOff)
				DBGLOG("rad", "radhdmipwr: link %u request failed 0x%x, verified %d", i, ret, off);

			if (logBackoff)
				DBGLOG("rad", "radhdmipwr: link %u does not answer DDC/CI, probing it once a minute", i);
		} else {
			uint8_t value = 0;
			auto power = readPowerModeReply(i, link, value);

			IOSimpleLockLock(stateLock);
			if (lk.link == link && lk.forcedOffline == forcedOffline) {
				lk.pendingRead = false;
				if (power == PowerMode::On || power == PowerMode::Off)
					lk.probeFailures = 0;
				else
					logBackoff = recordProbeFailureLocked(lk, t);

				if (power == PowerMode::On) {
					if (!lk.mccsVerified) {
						lk.mccsVerified = true;
						logVerified = true;
					}
					lk.offStreak = 0;
					if (lk.forcedOffline) {
						needAttach = true;
					} else if (lk.poweredOff) {
						lk.poweredOff = false;
						needRelink = true;
					}
				} else if (power == PowerMode::Off) {
					lk.mccsVerified = true;
					off = true;
					explicitOff = true;
				} else if (power == PowerMode::NoResponse) {
					off = lk.mccsVerified;
				}
			}
			IOSimpleLockUnlock(stateLock);

			if (logBackoff)
				DBGLOG("rad", "radhdmipwr: link %u does not answer DDC/CI, probing it once a minute", i);
			if (logVerified)
				DBGLOG("rad", "radhdmipwr: link %u answers DDC/CI power mode", i);

			if (needAttach) {
				SYSLOG("rad", "radhdmipwr: link %u display powered on, attaching", i);
				setLinkOffline(i, false);
				continue;
			}
			if (needRelink) {
				// The driver kept the link while off because it was the last online display;
				// run it through a short replug now so the display retrains cleanly.
				SYSLOG("rad", "radhdmipwr: link %u display powered on, relinking", i);
				setLinkOffline(i, true, t + RelinkHoldMs);
				nextDelayMs = min(nextDelayMs, RelinkHoldMs);
				continue;
			}
			// Malformed replies are treated as transient and retried at the next interval.
			if (off && !forcedOffline && !poweredOff)
				DBGLOG("rad", "radhdmipwr: link %u power mode %u value 0x%02X", i, static_cast<uint32_t>(power), value);
		}

		if (!off || forcedOffline)
			continue;

		bool needDetach = false;
		bool markKeptOff = false;
		bool needConfirm = false;
		uint32_t others = 0;
		uint32_t confirmTarget = explicitOff ? ExplicitOffConfirmCount : NoResponseConfirmCount;

		IOSimpleLockLock(stateLock);
		if (lk.link == link && !lk.forcedOffline && lk.online) {
			if (lk.poweredOff) {
				// Previously kept online only because it was the last display; detach now if
				// another display has since come online while this one is still powered off.
				others = countOtherOnlineLinksLocked(i);
				if (others > 0 || mode == ModeAllowLastDisplay) {
					lk.poweredOff = false;
					needDetach = true;
				}
			} else if (++lk.offStreak < confirmTarget) {
				needConfirm = true;
			} else {
				lk.offStreak = 0;
				others = countOtherOnlineLinksLocked(i);
				if (others > 0 || mode == ModeAllowLastDisplay) {
					needDetach = true;
				} else {
					lk.poweredOff = true;
					markKeptOff = true;
				}
			}
		}
		IOSimpleLockUnlock(stateLock);

		if (needConfirm) {
			nextDelayMs = min(nextDelayMs, ConfirmDelayMs);
		} else if (needDetach) {
			SYSLOG("rad", "radhdmipwr: link %u display powered off, detaching (%u other displays)", i, others);
			setLinkOffline(i, true);
		} else if (markKeptOff) {
			SYSLOG("rad", "radhdmipwr: link %u display powered off (last online display, will relink on power on)", i);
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

bool RADHdmiPower::breakerAllowsLocked(const Breaker &breaker, uint64_t now) {
	return breaker.untilMs == 0 || now >= breaker.untilMs;
}

bool RADHdmiPower::breakerRecordLocked(Breaker &breaker, IOReturn result, uint64_t now) {
	if (result == kIOReturnSuccess) {
		breaker.failCount = 0;
		return false;
	}
	if (now - breaker.windowStartMs > BreakerWindowMs) {
		breaker.windowStartMs = now;
		breaker.failCount = 1;
		return false;
	}
	if (++breaker.failCount >= BreakerThreshold) {
		breaker.untilMs = now + BreakerTripMs;
		breaker.failCount = 0;
		return true;
	}
	return false;
}

IOReturn RADHdmiPower::wrapControllerCreateHdcpServices(void *controller) {
	IOReturn ret = FunctionCast(wrapControllerCreateHdcpServices, callback->orgControllerCreateHdcpServices)(controller);
	if (ret != kIOReturnSuccess)
		return ret;

	bool validController = isInstanceOf(controller, callback->controllerMetaClass);
	bool logUnexpected = false;
	bool logMultiple = false;

	IOSimpleLockLock(callback->stateLock);
	if (callback->active) {
		if (!validController) {
			if (!callback->multipleControllers) {
				callback->multipleControllers = true;
				logUnexpected = true;
			}
		} else if (!callback->controller) {
			callback->controller = controller;
		} else if (callback->controller != controller && !callback->multipleControllers) {
			// Link indices and HPD sources are per controller, keep things simple and safe.
			callback->multipleControllers = true;
			logMultiple = true;
		}
	}
	IOSimpleLockUnlock(callback->stateLock);

	if (logUnexpected)
		SYSLOG("rad", "radhdmipwr: unexpected controller object, display polling disabled");
	else if (logMultiple)
		SYSLOG("rad", "radhdmipwr: multiple AMD display controllers found, display polling disabled");

	return ret;
}

IOReturn RADHdmiPower::wrapStartInterrupts(void *manager, IOWorkLoop *workLoop) {
	IOReturn ret = FunctionCast(wrapStartInterrupts, callback->orgStartInterrupts)(manager, workLoop);
	if (ret != kIOReturnSuccess || !workLoop)
		return ret;

	IOSimpleLockLock(callback->stateLock);
	bool shouldAttach = callback->active && !callback->multipleControllers && !callback->pollTimer;
	IOSimpleLockUnlock(callback->stateLock);

	if (!shouldAttach)
		return ret;

	// The action runs with the work loop gate closed, serialised with the driver's hot plug handling.
	auto timer = IOTimerEventSource::timerEventSource(workLoop, onPollTimer);
	if (!timer || workLoop->addEventSource(timer) != kIOReturnSuccess) {
		SYSLOG("rad", "radhdmipwr: failed to attach poll timer");
		OSSafeReleaseNULL(timer);
		return ret;
	}

	uint64_t t = nowMs();
	bool attached = false;
	IOSimpleLockLock(callback->stateLock);
	if (callback->active && !callback->multipleControllers && !callback->pollTimer) {
		callback->interruptManager = manager;
		callback->pollTimer = timer;
		callback->startMs = t;
		callback->controllerSleeping = false;
		callback->timerDeadlineMs = 0;
		attached = true;
	}
	IOSimpleLockUnlock(callback->stateLock);

	if (!attached) {
		workLoop->removeEventSource(timer);
		OSSafeReleaseNULL(timer);
		return ret;
	}

	callback->scheduleNextPoll(FastProbeMs);
	DBGLOG("rad", "radhdmipwr: poll timer started");
	return ret;
}

void RADHdmiPower::wrapSleepInterrupts(void *manager) {
	IOTimerEventSource *timer = nullptr;

	IOSimpleLockLock(callback->stateLock);
	if (manager && manager == callback->interruptManager) {
		callback->controllerSleeping = true;
		callback->timerDeadlineMs = 0;
		timer = callback->pollTimer;
	}
	IOSimpleLockUnlock(callback->stateLock);

	// Cancel and synchronise with any in-flight poll before the controller sleeps DAL hardware.
	if (timer)
		timer->cancelTimeout();

	FunctionCast(wrapSleepInterrupts, callback->orgSleepInterrupts)(manager);
}

void RADHdmiPower::wrapWakeInterrupts(void *manager) {
	FunctionCast(wrapWakeInterrupts, callback->orgWakeInterrupts)(manager);

	uint64_t t = nowMs();
	bool reschedule = false;

	IOSimpleLockLock(callback->stateLock);
	if (manager && manager == callback->interruptManager) {
		callback->controllerSleeping = false;
		// A reply requested before sleep is stale now.
		for (auto &lk : callback->links)
			lk.pendingRead = false;
		if (t + WakeGraceMs > callback->wakeGraceUntilMs)
			callback->wakeGraceUntilMs = t + WakeGraceMs;
		if (callback->active && !callback->multipleControllers) {
			callback->timerDeadlineMs = 0;
			reschedule = true;
		}
	}
	IOSimpleLockUnlock(callback->stateLock);

	if (reschedule)
		callback->scheduleNextPoll(WakeGraceMs);
}

void RADHdmiPower::wrapHandleHotPlug(void *manager, uint32_t hpdSource, uint32_t reason) {
	// A real HPD pulse on a detached or powered off display usually means it was powered on.
	bool fastProbe = false;

	IOSimpleLockLock(callback->stateLock);
	if (callback->active && !callback->multipleControllers && !callback->controllerSleeping &&
		manager == callback->interruptManager) {
		for (auto &lk : callback->links) {
			if (lk.link && lk.isHdmi && (lk.forcedOffline || lk.poweredOff) && lk.hpdSource == hpdSource) {
				lk.pendingRead = false;
				fastProbe = true;
				break;
			}
		}
	}
	IOSimpleLockUnlock(callback->stateLock);

	if (fastProbe)
		callback->scheduleNextPoll(FastProbeMs);

	FunctionCast(wrapHandleHotPlug, callback->orgHandleHotPlug)(manager, hpdSource, reason);
}

int32_t RADHdmiPower::wrapDetectLink(void *link, uint32_t reason, void *status) {
	auto org = FunctionCast(wrapDetectLink, callback->orgDetectLink);

	IOSimpleLockLock(callback->stateLock);
	bool enabledNow = callback->active && !callback->multipleControllers;
	IOSimpleLockUnlock(callback->stateLock);

	if (!enabledNow || !isInstanceOf(link, callback->linkMetaClass))
		return org(link, reason, status);

	// getAttribute fails on links that are not initialised yet.
	unsigned long ignored = 0;
	if (callback->orgLinkGetAttribute(link, LinkAttributeIgnore, &ignored) != kIOReturnSuccess)
		return org(link, reason, status);

	uint32_t linkIndex = callback->orgLinkGetLinkIndex(link);
	if (linkIndex >= MaxLinks)
		return org(link, reason, status);

	uint32_t hpdSource = callback->orgLinkGetHpdSource(link);
	bool forced = false;

	IOSimpleLockLock(callback->stateLock);
	auto &lk = callback->links[linkIndex];
	if (lk.link != link) {
		lk = {};
		lk.link = link;
	}
	lk.hpdSource = hpdSource;
	forced = lk.forcedOffline;
	IOSimpleLockUnlock(callback->stateLock);

	if (forced) {
		if (!ignored) {
			// Report the link as disconnected by ignoring it for the duration of the detection.
			if (callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 1) != kIOReturnSuccess ||
				!callback->orgLinkIsIgnored(link)) {
				callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 0);
				IOSimpleLockLock(callback->stateLock);
				callback->active = false;
				for (auto &tracked : callback->links) {
					tracked.forcedOffline = false;
					tracked.relinkAtMs = 0;
				}
				IOSimpleLockUnlock(callback->stateLock);
				SYSLOG("rad", "radhdmipwr: link %u cannot be ignored, disabling", linkIndex);
				return org(link, reason, status);
			}

			int32_t ret = org(link, reason, status);
			callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 0);
			IOSimpleLockLock(callback->stateLock);
			if (lk.link == link)
				lk.online = false;
			IOSimpleLockUnlock(callback->stateLock);
			return ret;
		}

		// Already ignored (e.g. concurrent detection on another thread): keep it reported offline
		// without clearing the attribute or resetting DDC state.
		int32_t ret = org(link, reason, status);
		IOSimpleLockLock(callback->stateLock);
		if (lk.link == link)
			lk.online = false;
		IOSimpleLockUnlock(callback->stateLock);
		return ret;
	}

	int32_t ret = org(link, reason, status);
	bool nowOnline = callback->orgLinkIsConnected(link);
	bool nowHdmi = nowOnline && (callback->orgLinkGetConnectedSignal(link) == SignalTypeHdmi);
	uint64_t t = nowMs();
	bool logTracking = false;
	bool bootHide = false;

	IOSimpleLockLock(callback->stateLock);
	if (lk.link == link) {
		bool bootWindow = callback->startMs == 0 || t < callback->startMs + BootGraceMs;
		if (nowOnline && nowHdmi && bootWindow && callback->controller != nullptr &&
			!lk.bootHideTried && !lk.mccsVerified) {
			// Keep this link hidden from the caller until its power state is known. Running the
			// original detection again under the ignore attribute makes it report disconnected
			// before WindowServer ever sees the display.
			lk.bootHideTried = true;
			lk.bootProbe = true;
			lk.bootHidden = true;
			lk.bootProbeConfirmed = false;
			lk.bootProbeDeadlineMs = 0;
			lk.bootNextProbeMs = 0;
			lk.isHdmi = true;
			lk.online = false;
			lk.forcedOffline = true;
			lk.relinkAtMs = 0;
			lk.offStreak = 0;
			lk.pendingRead = false;
			lk.probeFailures = 0;
			lk.nextProbeMs = 0;
			bootHide = true;
		} else {
			bool wasOnline = lk.online;
			lk.online = nowOnline;
			if (nowOnline) {
				// Displays may briefly report standby while the link is being brought up.
				if (!wasOnline)
					lk.settleUntilMs = t + SettleMs;
				if (nowHdmi != lk.isHdmi) {
					lk.isHdmi = nowHdmi;
					resetDdcStateLocked(lk);
					logTracking = nowHdmi;
				}
			} else {
				// A real disconnect, the next display on this connector may not support DDC/CI at all.
				resetDdcStateLocked(lk);
				lk.bootHideTried = false;
			}
		}
	}
	IOSimpleLockUnlock(callback->stateLock);

	if (bootHide) {
		bool ignored = callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 1) == kIOReturnSuccess &&
			callback->orgLinkIsIgnored(link);
		if (ignored) {
			int32_t hiddenRet = org(link, reason, status);
			callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 0);
			IOSimpleLockLock(callback->stateLock);
			if (lk.link == link)
				lk.online = false;
			IOSimpleLockUnlock(callback->stateLock);
			callback->scheduleNextPoll(FastProbeMs);
			DBGLOG("rad", "radhdmipwr: hiding link %u at boot until power state is known", linkIndex);
			return hiddenRet;
		}

		callback->orgLinkSetAttribute(link, LinkAttributeIgnore, 0);
		IOSimpleLockLock(callback->stateLock);
		if (lk.link == link && lk.bootHidden) {
			lk.bootProbe = false;
			lk.bootHidden = false;
			lk.bootProbeDeadlineMs = 0;
			lk.bootNextProbeMs = 0;
			lk.forcedOffline = false;
			lk.online = nowOnline;
			lk.isHdmi = nowHdmi;
			lk.settleUntilMs = t + SettleMs;
		}
		IOSimpleLockUnlock(callback->stateLock);
		SYSLOG("rad", "radhdmipwr: link %u cannot be ignored, not hiding at boot", linkIndex);
		return ret;
	}

	if (logTracking)
		DBGLOG("rad", "radhdmipwr: tracking HDMI display on link %u hpd %u", linkIndex, hpdSource);

	return ret;
}

IOReturn RADHdmiPower::wrapDoPowerStateChange(void *framebuffer, uint32_t state) {
	IOReturn ret = FunctionCast(wrapDoPowerStateChange, callback->orgDoPowerStateChange)(framebuffer, state);
	if (!framebuffer)
		return ret;

	uint64_t t = nowMs();
	IOSimpleLockLock(callback->stateLock);
	if (callback->active && !callback->multipleControllers) {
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
			if (t + WakeGraceMs > callback->wakeGraceUntilMs)
				callback->wakeGraceUntilMs = t + WakeGraceMs;
		}
	}
	IOSimpleLockUnlock(callback->stateLock);
	return ret;
}

IOReturn RADHdmiPower::wrapAgdcI2cTransferHelper(void *agdc, void *request, uint32_t operation) {
	auto org = FunctionCast(wrapAgdcI2cTransferHelper, callback->orgAgdcI2cTransferHelper);

	uint64_t t = nowMs();
	IOSimpleLockLock(callback->stateLock);
	bool enabledNow = callback->active;
	bool allowed = !enabledNow || breakerAllowsLocked(callback->agdcBreaker, t);
	IOSimpleLockUnlock(callback->stateLock);

	if (!enabledNow)
		return org(agdc, request, operation);
	if (!allowed)
		return kIOReturnNotResponding;

	IOReturn ret = org(agdc, request, operation);

	uint64_t t2 = nowMs();
	IOSimpleLockLock(callback->stateLock);
	bool tripped = breakerRecordLocked(callback->agdcBreaker, ret, t2);
	IOSimpleLockUnlock(callback->stateLock);

	if (tripped)
		DBGLOG("rad", "radhdmipwr: AGDC I2C failing (0x%x), pausing for %llu ms", ret, BreakerTripMs);

	return ret;
}

IOReturn RADHdmiPower::wrapHdcpI2cReadBytes(void *proxy, uint32_t address, uint8_t offset, uint8_t *buffer, uint32_t length, bool useOffset) {
	auto org = FunctionCast(wrapHdcpI2cReadBytes, callback->orgHdcpI2cReadBytes);

	uint64_t t = nowMs();
	IOSimpleLockLock(callback->stateLock);
	bool enabledNow = callback->active;
	bool allowed = true;
	if (enabledNow) {
		auto breaker = callback->hdcpBreakerForLocked(proxy);
		allowed = breakerAllowsLocked(*breaker, t);
	}
	IOSimpleLockUnlock(callback->stateLock);

	if (!enabledNow)
		return org(proxy, address, offset, buffer, length, useOffset);
	if (!allowed)
		return kIOReturnNotResponding;

	IOReturn ret = org(proxy, address, offset, buffer, length, useOffset);

	uint64_t t2 = nowMs();
	IOSimpleLockLock(callback->stateLock);
	auto breaker = callback->hdcpBreakerForLocked(proxy);
	bool tripped = breakerRecordLocked(*breaker, ret, t2);
	IOSimpleLockUnlock(callback->stateLock);

	if (tripped)
		DBGLOG("rad", "radhdmipwr: HDCP I2C failing (0x%x), pausing for %llu ms", ret, BreakerTripMs);

	return ret;
}

IOReturn RADHdmiPower::wrapHdcpI2cWriteBytes(void *proxy, uint32_t address, uint8_t offset, uint8_t *buffer, uint32_t length, bool useOffset) {
	auto org = FunctionCast(wrapHdcpI2cWriteBytes, callback->orgHdcpI2cWriteBytes);

	uint64_t t = nowMs();
	IOSimpleLockLock(callback->stateLock);
	bool enabledNow = callback->active;
	bool allowed = true;
	if (enabledNow) {
		auto breaker = callback->hdcpBreakerForLocked(proxy);
		allowed = breakerAllowsLocked(*breaker, t);
	}
	IOSimpleLockUnlock(callback->stateLock);

	if (!enabledNow)
		return org(proxy, address, offset, buffer, length, useOffset);
	if (!allowed)
		return kIOReturnNotResponding;

	IOReturn ret = org(proxy, address, offset, buffer, length, useOffset);

	uint64_t t2 = nowMs();
	IOSimpleLockLock(callback->stateLock);
	auto breaker = callback->hdcpBreakerForLocked(proxy);
	bool tripped = breakerRecordLocked(*breaker, ret, t2);
	IOSimpleLockUnlock(callback->stateLock);

	if (tripped)
		DBGLOG("rad", "radhdmipwr: HDCP I2C failing (0x%x), pausing for %llu ms", ret, BreakerTripMs);

	return ret;
}
