/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */
#include <IOKit/IOLib.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <pie/usb.h>
#include "r33_os.h"
#include "r33_family.h"
#include "r33_station.h"
#include "r33_tx.h"
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <pie80211/PIE80211Controller.h>
#include <pie80211/ioctl.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wzero-as-null-pointer-constant"
#pragma clang diagnostic ignored "-Wshadow-field"
#pragma clang diagnostic ignored "-Wdocumentation"
#pragma clang diagnostic ignored "-Wdocumentation-html"
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop

#include "r33_worker.h"
#include "r33_stats.h"

class RTW8733USB : public PIE80211Controller {
	OSDeclareDefaultStructors(RTW8733USB);
	PIEUSBInterface *fUSB;
	struct r33_hw *fHardware;
	uint8_t *fTableBytes, *fFirmwareBytes;
	size_t fTableLength, fFirmwareLength;
	uint8_t fOut, fIn, fOuts[4];
	uint16_t fInMaxPacket;
	bool fOutQueues[4];
	bool fQueue, fOpened, fCleaning;
	unsigned fAllocations, fQueues;
	uint32_t fSubmitted, fCompleted, fCancelled;
	uint32_t fPending, fCompletion, fActual;
	uint32_t fRawError,fPendingStation;
	struct r33_transport_stats fCounters;
	struct r33_stats_snapshot fStatsSnapshot;
	uint32_t fDebugSampling;
	struct r33_receive_snapshot fRegisterSample,fDwellSample,fReceiveBegin,fDwellBegin;
	uint64_t fRegisterTime,fDwellTime,fReceiveBeginTime,fDwellBeginTime,fDwellSamples,fDwellCRC;
	uint64_t fInputStarted,fInputBaseCallbacks,fInputStopTime,fInputStopAge,fInputStopCallbacks,fFIFOChanges;
	uint32_t fInputStopValues[4],fInputStopErrors[2];
	uint16_t fInputStopFrequency;
	bool fLoggedRX;
	void snapshotStats(void);
	void sampleReceive(bool=false);
	void sampleHealth(void);
	struct r33_health fHealth;
	int startInput(void);
	int stopInput(void);
	void sampleInputStop(bool);
	R33Worker *fWorker;
	struct r33_start fStart;
	IOCommandGate *fStatsGate;
	bool fStatsGateAdded;
	static IOReturn statisticsNodes(OSObject *,void *,void *,void *,void *);
	IOLock *fStateLock;
	struct r33_family *fFamily;
	struct r33_rx_ring *fRing;
	struct r33_rx_epochs fInputEpoch;
	uint64_t fReceiveClockEpoch;
	uint32_t fReceiveClock;
	bool fDataProblem;
	uint32_t fClosing, fReceiveFrequency, fReceiveError;
	uint32_t fRxCallbacks;
	unsigned fOutCount;
	bool fRxQueue, fAttached, fDumpRegistered, fDiagnosticsOwner;
	char *fDumpBuffer;
	size_t fDumpLength;
	uint32_t fDumpState;
	int fDumpError;
	void capture(void);
	void radioReadback(void);
	int send(unsigned,const uint8_t *,size_t,bool);
	static int sendFrame(void *,unsigned,const uint8_t *,size_t);
	static void received(OSObject *,void *,uint32_t,IOReturn);
	static void work(void *);
	static void kick(void *);
	static int channel(void *,uint16_t);
	static int receive(void *,enum r33_receive_action);
	static void *allocate(void *,size_t);
	static void releaseMemory(void *,void *,size_t);
	static void failure(void *,const char *,int);
	static int recover(void *);
	static uint64_t inputTime(void *);
	static void lockState(void *);
	static void unlockState(void *);
	int receiveQueue(enum r33_receive_action);
	int switchChannel(uint16_t);
	static void completed(OSObject *, void *, uint32_t, IOReturn);
	static int readRegister(void *, uint16_t, unsigned, uint32_t *);
	static int writeRegister(void *, uint16_t, unsigned, uint32_t);
	static int sendPacket(void *, const uint8_t *, size_t);
	static uint64_t now(void *);
	static void delay(void *, unsigned);
	bool property(const char *, uint32_t) const;
	bool endpoints(void);
	int control(bool, uint16_t, unsigned, uint32_t *);
	int run(void);
	int loadFiles(struct r33_firmware *);
	void cleanup(void);
	void shutdown(void);
	void releaseFile(uint8_t **, size_t *);
public:
	static int referenceDump SYSCTL_HANDLER_ARGS;
	static int statistics SYSCTL_HANDLER_ARGS;
	static int debugSampling SYSCTL_HANDLER_ARGS;
	virtual UInt32 outputPacket(mbuf_t,void *) override;
	virtual bool start(IOService *) override;
	virtual void stop(IOService *) override;
	virtual bool didTerminate(IOService *,IOOptionBits,bool *) override;
};
OSDefineMetaClassAndStructors(RTW8733USB, PIE80211Controller);
static RTW8733USB *dumpOwner;
static const size_t dumpCapacity = 98304;
SYSCTL_DECL(_debug);
SYSCTL_NODE(_debug,OID_AUTO,rtw8733bu,CTLFLAG_RD|CTLFLAG_LOCKED,NULL,"RTL8733BU diagnostics");
SYSCTL_PROC(_debug_rtw8733bu,OID_AUTO,reference_dump,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,
	NULL,0,RTW8733USB::referenceDump,"A","Usage: read the station register reference capture");
SYSCTL_PROC(_debug_rtw8733bu,OID_AUTO,debug_sampling,CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,
	NULL,0,RTW8733USB::debugSampling,"I","Usage: enable optional register and dwell sampling");
SYSCTL_PROC(_debug_rtw8733bu,OID_AUTO,stats,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,
	NULL,0,RTW8733USB::statistics,"A","Usage: read USB, receive, transmit and scan counters");

bool
RTW8733USB::property(const char *name, uint32_t expected) const
{
	OSNumber *value = OSDynamicCast(OSNumber, fUSB->getProperty(name));
	return value != NULL && value->unsigned32BitValue() == expected;
}

bool
RTW8733USB::endpoints(void)
{
	unsigned in_count = 0, out_count = 0;
	uint32_t seen = 0;
	if (fUSB->numEndpoints > 16)
		return false;
	for (unsigned i = 0; i < fUSB->numEndpoints; ++i) {
		const PIEUSBEndpoint &ep = fUSB->endpoints[i];
		unsigned index = (ep.address & 15U) + ((ep.address & 128U) != 0 ? 16U : 0U);
		if ((ep.address & 15) == 0 || (ep.address & 0x70) != 0 || (seen & (1U << index)) != 0)
			return false;
		seen |= 1U << index;
		if ((ep.attributes & 3) != 2)
			continue;
		if (ep.maxPacket != 512)
			return false;
		if ((ep.address & 128) != 0) {
			fIn = ep.address;
			fInMaxPacket = ep.maxPacket;
			++in_count;
		} else {
			if (out_count == 0)
				fOut = ep.address;
			if (out_count < 4) fOuts[out_count] = ep.address;
			++out_count;
		}
	}
	fOutCount = out_count;
	return in_count == 1 && out_count >= 2 && out_count <= 4;
}

int
RTW8733USB::control(bool write, uint16_t address, unsigned width, uint32_t *value)
{
	uint8_t wire[4] = {};
	if (__atomic_load_n(&fClosing,__ATOMIC_ACQUIRE) && !fCleaning) return ENXIO;
	if ((width != 1 && width != 2 && width != 4) || (uint32_t)address + width > 65536U)
		return EINVAL;
	if (write) {
		if (address <= 0x33 && (uint32_t)address + width > 0x30 &&
		    (address != 0x30 || width != 4 || (*value & R33_BIT(31)) != 0))
			return EACCES;
		if (address <= 0x37 && (uint32_t)address + width > 0x34 &&
		    (address != 0x34 || width != 4 || (*value & R33_BIT(31)) != 0))
			return EACCES;
		r33_store32(wire, *value);
	}
	IOReturn result = fUSB->controlRequest(write ? 0x40 : 0xc0, 5, address, 0, (uint16_t)width, wire);
	if (result != kIOReturnSuccess) {
		fRawError = result;
		return result == kIOReturnNoDevice ? ENXIO : EIO;
	}
	if (!write)
		*value = width == 1 ? wire[0] : width == 2 ? r33_le16(wire) : r33_le32(wire);
	return 0;
}

int
RTW8733USB::readRegister(void *context, uint16_t reg, unsigned width, uint32_t *value)
{
	return static_cast<RTW8733USB *>(context)->control(false, reg, width, value);
}

int
RTW8733USB::writeRegister(void *context, uint16_t reg, unsigned width, uint32_t value)
{
	return static_cast<RTW8733USB *>(context)->control(true, reg, width, &value);
}

uint64_t
RTW8733USB::now(void *)
{
	return r33_now_ms();
}

void
RTW8733USB::delay(void *, unsigned us)
{
	if (us >= 1000)
		IOSleep((us + 999) / 1000);
	else
		IODelay(us);
}

void
RTW8733USB::completed(OSObject *owner, void *, uint32_t length, IOReturn status)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(owner);
	__atomic_add_fetch(&self->fCounters.out_completed,1,__ATOMIC_RELAXED);
	__atomic_store_n(&self->fCounters.out_last_status,(uint32_t)status,__ATOMIC_RELAXED);
	__atomic_store_n(&self->fCounters.out_last_length,length,__ATOMIC_RELAXED);
	if (__atomic_load_n(&self->fPendingStation,__ATOMIC_ACQUIRE))
		__atomic_add_fetch(&self->fCounters.station_completed,1,__ATOMIC_RELAXED);
	if (status == kIOReturnSuccess) {
		__atomic_add_fetch(&self->fCounters.out_success,1,__ATOMIC_RELAXED);
		__atomic_add_fetch(&self->fCounters.out_bytes,length,__ATOMIC_RELAXED);
	} else __atomic_add_fetch(&self->fCounters.out_failed,1,__ATOMIC_RELAXED);
	__atomic_store_n(&self->fActual, length, __ATOMIC_RELAXED);
	__atomic_store_n(&self->fCompletion, (uint32_t)status, __ATOMIC_RELAXED);
	__atomic_add_fetch(&self->fCompleted, 1, __ATOMIC_RELAXED);
	__atomic_store_n(&self->fPending, 0, __ATOMIC_RELEASE);
}

int
RTW8733USB::sendPacket(void *context,const uint8_t *bytes,size_t length)
{
	return static_cast<RTW8733USB *>(context)->send(0,bytes,length,false);
}

int
RTW8733USB::sendFrame(void *context,unsigned pipe,const uint8_t *bytes,size_t length)
{
	return static_cast<RTW8733USB *>(context)->send(pipe,bytes,length,true);
}

int
RTW8733USB::send(unsigned pipe,const uint8_t *bytes,size_t length,bool station)
{
	__atomic_add_fetch(&fCounters.out_submits,1,__ATOMIC_RELAXED);
	if (pipe >= fOutCount || !fOutQueues[pipe] || length > 16384 ||
		__atomic_load_n(&fPending,__ATOMIC_ACQUIRE) != 0) {
		__atomic_add_fetch(&fCounters.out_busy,1,__ATOMIC_RELAXED); return EBUSY;
	}
	__atomic_store_n(&fPendingStation,station ? 1U : 0U,__ATOMIC_RELEASE);
	__atomic_store_n(&fCounters.out_last_endpoint,fOuts[pipe],__ATOMIC_RELAXED);
	__atomic_store_n(&fCounters.out_last_requested,length,__ATOMIC_RELAXED);
	__atomic_store_n(&fPending,1,__ATOMIC_RELEASE);
	IOReturn status = fUSB->queueBulkOut(fOuts[pipe],bytes,(uint32_t)length);
	if (status != kIOReturnSuccess) {
		__atomic_store_n(&fPending,0,__ATOMIC_RELEASE); fRawError = status;
		__atomic_add_fetch(&fCounters.out_submit_error,1,__ATOMIC_RELAXED);
		__atomic_store_n(&fCounters.out_last_status,(uint32_t)status,__ATOMIC_RELAXED);
		return status == kIOReturnNoDevice ? ENXIO : EIO;
	}
	++fSubmitted;
	__atomic_add_fetch(&fCounters.out_queued,1,__ATOMIC_RELAXED);
	if (station) __atomic_add_fetch(&fCounters.station_out,1,__ATOMIC_RELAXED);
	else __atomic_add_fetch(&fCounters.firmware_out,1,__ATOMIC_RELAXED);
	uint64_t end = r33_now_ms()+2000;
	if (end > fHardware->deadline) end = fHardware->deadline;
	while (__atomic_load_n(&fPending,__ATOMIC_ACQUIRE) != 0) {
		if (r33_now_ms() >= end) {
			__atomic_add_fetch(&fCounters.out_timeout,1,__ATOMIC_RELAXED); return ETIMEDOUT;
		}
		IOSleep(1);
	}
	status = (IOReturn)__atomic_load_n(&fCompletion,__ATOMIC_RELAXED);
	if (status != kIOReturnSuccess) {
		fRawError = status; return status == kIOReturnNoDevice ? ENXIO : EIO;
	}
	if (__atomic_load_n(&fActual,__ATOMIC_RELAXED) != length) {
		__atomic_add_fetch(&fCounters.out_short,1,__ATOMIC_RELAXED); return EIO;
	}
	return 0;
}

void
RTW8733USB::releaseFile(uint8_t **bytes, size_t *length)
{
	if (*bytes != NULL) {
		IOFree(*bytes, *length);
		*bytes = NULL;
		*length = 0;
		--fAllocations;
	}
}

int
RTW8733USB::loadFiles(struct r33_firmware *firmware)
{
	const char *path = fHardware->cut == 2 ?
	    "/usr/share/firmware/rtw88/rtw8733b_fw_c.bin" : "/usr/share/firmware/rtw88/rtw8733b_fw.bin";
	const char *file = "rtw8733b_tables.bin";
	int error = r33_file_read("/usr/share/firmware/rtw88/rtw8733b_tables.bin", R33_TABLE_MAX,
	    &fTableBytes, &fTableLength);
	if (error == 0) {
		++fAllocations;
		error = r33_tables_parse(fTableBytes, fTableLength, &fHardware->tables);
		if (error == 0 && fHardware->tables.section[18].bytes == NULL) error = EINVAL;
	}
	if (error == 0) {
		file = fHardware->cut == 2 ? "rtw8733b_fw_c.bin" : "rtw8733b_fw.bin";
		error = r33_file_read(path, R33_FW_MAX, &fFirmwareBytes, &fFirmwareLength);
		if (error == 0) {
			++fAllocations;
			error = r33_firmware_validate(fFirmwareBytes, fFirmwareLength, fHardware->cut, firmware);
		}
	}
	if (error != 0) {
		fDataProblem = true;
		pie80211_drv_data_problem(1);
		IOLog("RTW8733BU: %s unavailable/old error=%d; need RX=3 station=4\n",file,error);
	}
	return error;
}

int
RTW8733USB::run(void)
{
	struct r33_firmware firmware;
	const char *stage = "identity";
	const uint8_t *mac;
	IOReturn queue_status;
	struct r33_hooks hooks;
	struct r33_family *family;
	int error;
	RTW8733USB *expected = NULL;
	fHardware = static_cast<r33_hw *>(IOMallocZero(sizeof(*fHardware)));
	if (fHardware == NULL) {
		IOLog("RTW8733BU: allocation failed\n");
		return ENOMEM;
	}
	++fAllocations;
	fHardware->io = {this, readRegister, writeRegister, sendPacket, now, delay};
	r33_budget(fHardware, 30000);
	error = r33_identity(fHardware);
	IOLog("RTW8733BU: chip=%02x cut=%u rom=%u rf=%u\n", fHardware->chip,
	    fHardware->cut, fHardware->rom, fHardware->rf_type);
	if (fHardware->secure && error == ENOTSUP) {
		IOLog("RTW8733BU: secure download required; stage 1 stopped\n");
		return error;
	}
	if (error != 0)
		goto fail;
	stage = "data files";
	error = loadFiles(&firmware);
	if (error != 0)
		return error;
	IOLog("RTW8733BU: data files validated\n");
	stage = "power on";
	error = r33_power(fHardware, true);
	if (error != 0)
		goto fail;
	IOLog("RTW8733BU: power on\n");
	stage = "bulk queue";
	for (unsigned i = 0; i < fOutCount; ++i) {
		queue_status = fUSB->clearHalt(fOuts[i]);
		if (queue_status == kIOReturnSuccess)
			queue_status = fUSB->startBulkQueue(fOuts[i],16384,1,this,completed);
		if (queue_status != kIOReturnSuccess) { fRawError = queue_status; error = EIO; goto fail; }
		fOutQueues[i] = true; ++fQueues;
	}
	fQueue = true;
	stage = "firmware";
	error = r33_download(fHardware, &firmware);
	if (error != 0)
		goto fail;
	IOLog("RTW8733BU: firmware running v=%u.%u.%u ready=c078\n",
	    firmware.version, firmware.subversion, firmware.subindex);
	stage = "eFuse";
	error = r33_efuse_read(fHardware);
	if (error != 0)
		goto fail;
	mac = fHardware->logical + 0x108;
	IOLog("RTW8733BU: eFuse MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
	    mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
	IOLog("RTW8733BU: stage 1 ready\n");
	IOLog("RTW8733BU: power tracking mode=%u\n",fHardware->logical[0xc8] >> 4);
	stage = "radio setup";
	fHardware->bulk_outs = (uint8_t)fOutCount;
	r33_budget(fHardware,30000);
	error = r33_radio_setup(fHardware);
	radioReadback();
	if (error != 0) goto fail;
	IOLog("RTW8733BU: radio configured rfe=%u package=unknown\n",fHardware->rfe);
	stage = "station setup";
	error = r33_station_setup(fHardware);
	if (error != 0) goto fail;
	stage = "receive resources";
	fRing = static_cast<r33_rx_ring *>(allocate(this,sizeof(*fRing)));
	if (fRing == NULL) { error = ENOMEM; goto fail; }
	fStateLock = IOLockAlloc();
	if (fStateLock == NULL) { error = ENOMEM; goto fail; }
	++fAllocations;
	stage = "family attach";
	hooks = {this,kick,channel,receive,sendFrame,allocate,releaseMemory,failure,lockState,unlockState,recover,inputTime};
	family = r33_family_new(fHardware,&hooks,&error);
	__atomic_store_n(&fFamily,family,__ATOMIC_RELEASE);
	if (fFamily == NULL) goto fail;
	if (!attachDriver(r33_family_driver(fFamily))) { error = EIO; goto fail; }
	fAttached = true;
	if (__atomic_compare_exchange_n(&dumpOwner,&expected,this,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
		fDiagnosticsOwner = true;
		fStatsGate = IOCommandGate::commandGate(this,statisticsNodes);
		if (fStatsGate == NULL) { error = ENOMEM; goto fail; }
		if (getWorkLoop()->addEventSource(fStatsGate) != kIOReturnSuccess) { error = EIO; goto fail; }
		fStatsGateAdded = true;
		fDumpBuffer = static_cast<char *>(allocate(this,dumpCapacity));
		if (fDumpBuffer == NULL) { error = ENOMEM; goto fail; }
		sysctl__debug_rtw8733bu_stats.oid_arg1 = this;
		sysctl__debug_rtw8733bu_reference_dump.oid_arg1 = this;
		sysctl__debug_rtw8733bu_debug_sampling.oid_arg1 = this;
		sysctl_register_oid(&sysctl__debug_rtw8733bu);
		sysctl_register_oid(&sysctl__debug_rtw8733bu_reference_dump);
		sysctl_register_oid(&sysctl__debug_rtw8733bu_stats);
		sysctl_register_oid(&sysctl__debug_rtw8733bu_debug_sampling);
		fDumpRegistered = true;
	}
	IOLog("RTW8733BU: station ready, 2G 20 MHz legacy CCMP\n");
	return 0;
fail:
	failure(this,stage,error);
	return error;
}

void
RTW8733USB::cleanup(void)
{
	fCleaning = true;
	__atomic_store_n(&fReceiveFrequency,0,__ATOMIC_RELEASE);
	r33_rx_epoch_publish(&fInputEpoch,0,r33_now_ms());
	if (fDataProblem) { pie80211_drv_data_problem(-1); fDataProblem = false; }
	if (fDumpRegistered) {
		sysctl_unregister_oid(&sysctl__debug_rtw8733bu_debug_sampling);
		sysctl_unregister_oid(&sysctl__debug_rtw8733bu_stats);
		sysctl_unregister_oid(&sysctl__debug_rtw8733bu_reference_dump);
		sysctl_unregister_oid(&sysctl__debug_rtw8733bu);
		fDumpRegistered = false;
	}
	if (fDiagnosticsOwner) {
		__atomic_store_n(&dumpOwner,(RTW8733USB *)NULL,__ATOMIC_RELEASE);
		fDiagnosticsOwner = false;
	}
	if (fStatsGateAdded) { getWorkLoop()->removeEventSource(fStatsGate); fStatsGateAdded = false; }
	OSSafeReleaseNULL(fStatsGate);
	if (fFamily != NULL) r33_family_close(fFamily);
	if (fAttached) { detachDriver(); fAttached = false; }
	if (fHardware != NULL && fHardware->radio_ready) {
		r33_budget(fHardware,3000);
		(void)r33_station_quiet(fHardware);
		int error = receiveQueue(R33_RECEIVE_STOP);
		if (error != 0) failure(this,"RX shutdown",error);
		r33_budget(fHardware,3000);
		for (unsigned i = 0; i < 5; ++i) (void)r33_cam_clear(fHardware,i);
	}
	if (fRxQueue && stopInput() != 0)
		IOLog("RTW8733BU: RX stop status=%08x\n",fRawError);
	if (fFamily != NULL) {
		const struct r33_rx_stats *stats = r33_family_stats(fFamily);
		IOLog("RTW8733BU: RX frames=%llu malformed=%llu PHY=%llu\n",(unsigned long long)stats->frames,(unsigned long long)stats->malformed,(unsigned long long)stats->phy_errors);
		IOLog("RTW8733BU: RX C2H=%llu unknown=%llu ring drops=%u\n",(unsigned long long)stats->c2h,(unsigned long long)stats->unknown_c2h,
		    fRing != NULL ? __atomic_load_n(&fRing->dropped,__ATOMIC_RELAXED) : 0);
		IOLog("RTW8733BU: RX CRC=%llu discarded=%llu callbacks=%u\n",
		    (unsigned long long)stats->crc_errors,(unsigned long long)stats->discarded,
		    __atomic_load_n(&fRxCallbacks,__ATOMIC_RELAXED));
		r33_family_delete(fFamily); fFamily = NULL;
	}
	if (fStateLock != NULL) { IOLockFree(fStateLock); fStateLock = NULL; --fAllocations; }
	if (fRing != NULL) { releaseMemory(this,fRing,sizeof(*fRing)); fRing = NULL; }
	for (unsigned i = 0; i < fOutCount; ++i) {
		if (!fOutQueues[i]) continue;
		IOReturn status = fUSB->stopBulkQueue(fOuts[i]);
		fOutQueues[i] = false; --fQueues;
		if (status != kIOReturnSuccess && status != kIOReturnNotFound)
			IOLog("RTW8733BU: queue stop status=%08x\n",status);
	}
	fQueue = false;
	if (__atomic_exchange_n(&fPending,0,__ATOMIC_ACQ_REL) != 0) ++fCancelled;
	if (fDumpBuffer != NULL) { releaseMemory(this,fDumpBuffer,dumpCapacity); fDumpBuffer = NULL; }
	if (fHardware != NULL && fHardware->power_touched) {
		r33_budget(fHardware, 5000);
		int error = r33_power(fHardware, false);
		if (error == 0)
			IOLog("RTW8733BU: power off\n");
		else
			IOLog("RTW8733BU: power off failed error=%d reg=%04x\n", error, fHardware->failed_register);
	}
	releaseFile(&fFirmwareBytes, &fFirmwareLength);
	releaseFile(&fTableBytes, &fTableLength);
	if (fHardware != NULL) {
		memset(fHardware, 0, sizeof(*fHardware));
		IOFree(fHardware, sizeof(*fHardware));
		fHardware = NULL;
		--fAllocations;
	}
	IOLog("RTW8733BU: cleanup allocations=%u queues=%u\n", fAllocations, fQueues);
	IOLog("RTW8733BU: teardown submitted=%u completed=%u cancelled=%u\n", fSubmitted,
	    __atomic_load_n(&fCompleted, __ATOMIC_RELAXED), fCancelled);
	fCleaning = false;
}

void
RTW8733USB::shutdown(void)
{
	__atomic_store_n(&fClosing,1,__ATOMIC_RELEASE);
	if (fWorker != NULL) fWorker->stop();
	cleanup();
	OSSafeReleaseNULL(fWorker);
	if (fOpened) {
		fUSB->close(this);
		fOpened = false;
	}
	OSSafeReleaseNULL(fUSB);
}

bool
RTW8733USB::start(IOService *provider)
{
	uint32_t enabled = 1;
	fUSB = NULL;
	fHardware = NULL;
	memset(&fCounters,0,sizeof(fCounters)); memset(&fHealth,0,sizeof(fHealth));
	memset(&fStatsSnapshot,0,sizeof(fStatsSnapshot)); fDebugSampling = 0;
	memset(&fRegisterSample,0,sizeof(fRegisterSample)); memset(&fDwellSample,0,sizeof(fDwellSample));
	memset(&fReceiveBegin,0,sizeof(fReceiveBegin)); memset(&fDwellBegin,0,sizeof(fDwellBegin));
	fRegisterTime = fDwellTime = fReceiveBeginTime = fDwellBeginTime = fDwellSamples = fDwellCRC = 0; fLoggedRX = false;
	fInputStarted = fInputBaseCallbacks = fInputStopTime = fInputStopAge = fInputStopCallbacks = fFIFOChanges = 0;
	memset(fInputStopValues,0,sizeof(fInputStopValues)); memset(fInputStopErrors,0,sizeof(fInputStopErrors));
	fInputStopFrequency = fInMaxPacket = 0;
	fPendingStation = 0;
	fWorker = NULL; fFamily = NULL; fRing = NULL;
	fStart = {};
	memset(&fInputEpoch,0,sizeof(fInputEpoch)); fDataProblem = false;
	fReceiveClockEpoch = 0; fReceiveClock = 0;
	fStatsGate = NULL; fStatsGateAdded = false;
	fStateLock = NULL;
	fClosing = fReceiveFrequency = fReceiveError = fRxCallbacks = 0;
	fRxQueue = fAttached = fDumpRegistered = fDiagnosticsOwner = false; fOutCount = 0;
	fDumpBuffer = NULL; fDumpLength = 0; fDumpState = 0; fDumpError = 0;
	memset(fOuts,0,sizeof(fOuts)); memset(fOutQueues,0,sizeof(fOutQueues));
	fTableBytes = fFirmwareBytes = NULL;
	fTableLength = fFirmwareLength = 0;
	fQueue = fOpened = fCleaning = false;
	fAllocations = fQueues = 0;
	fSubmitted = fCompleted = fCancelled = fPending = fCompletion = fActual = fRawError = 0;
	fIn = fOut = 0;
	if (PE_parse_boot_argn("pie_wifi", &enabled, sizeof(enabled)) && enabled == 0)
		return false;
	if (!PIE80211Controller::start(provider))
		return false;
	fUSB = OSDynamicCast(PIEUSBInterface, provider);
	if (fUSB == NULL) {
		PIE80211Controller::stop(provider);
		return false;
	}
	fUSB->retain();
	if (!property("idVendor", 0x0bda) || !property("idProduct", 0xb733) ||
	    !property("bInterfaceClass", 255) || !property("bInterfaceSubClass", 255) ||
	    !property("bInterfaceProtocol", 255) || !property("speed", 3) || !endpoints()) {
		IOLog("RTW8733BU: unsupported interface or bulk topology\n");
		goto fail;
	}
	if (!fUSB->open(this)) {
		IOLog("RTW8733BU: WiFi interface already open\n");
		goto fail;
	}
	fOpened = true;
	IOLog("RTW8733BU: match 0bda:b733 if=%u high speed in=%02x out=%02x\n", fUSB->number, fIn, fOut);
	fWorker = R33Worker::create(work,this);
	if (fWorker == NULL) goto fail;
	fWorker->kick();
	return true;
fail:
	shutdown();
	PIE80211Controller::stop(provider);
	return false;
}

bool
RTW8733USB::didTerminate(IOService *provider,IOOptionBits options,bool *defer)
{
	if (fOpened && provider == fUSB) { fUSB->close(this); fOpened = false; }
	return PIE80211Controller::didTerminate(provider,options,defer);
}

void
RTW8733USB::stop(IOService *provider)
{
	shutdown();
	PIE80211Controller::stop(provider);
}

void
RTW8733USB::received(OSObject *owner,void *data,uint32_t length,IOReturn status)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(owner);
	uint64_t callback_ms = r33_now_ms();
	__atomic_add_fetch(&self->fRxCallbacks,1,__ATOMIC_RELAXED);
	__atomic_add_fetch(&self->fCounters.in_completed,1,__ATOMIC_RELAXED);
	__atomic_store_n(&self->fCounters.in_last_callback_ms,callback_ms,__ATOMIC_RELAXED);
	__atomic_store_n(&self->fCounters.in_last_status,(uint32_t)status,__ATOMIC_RELAXED);
	__atomic_store_n(&self->fCounters.in_last_length,length,__ATOMIC_RELAXED);
	if (status == kIOReturnSuccess) {
		__atomic_add_fetch(&self->fCounters.in_success,1,__ATOMIC_RELAXED);
		__atomic_add_fetch(&self->fCounters.in_bytes,length,__ATOMIC_RELAXED);
		if (length == 0) __atomic_add_fetch(&self->fCounters.in_empty,1,__ATOMIC_RELAXED);
	} else __atomic_add_fetch(&self->fCounters.in_failed,1,__ATOMIC_RELAXED);
	if (__atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) return;
	if (status != kIOReturnSuccess) {
		__atomic_store_n(&self->fReceiveFrequency,0,__ATOMIC_RELEASE);
		__atomic_store_n(&self->fReceiveError,(uint32_t)status,__ATOMIC_RELEASE);
		self->fWorker->kick();
		return;
	}
	bool timed;
	uint64_t epoch = r33_rx_epoch_complete(&self->fInputEpoch,data,callback_ms,&timed);
	uint16_t frequency = (uint16_t)epoch;
	if (r33_rx_push_epoch(self->fRing,data,length,frequency,epoch,timed) == 0) {
		__atomic_add_fetch(&self->fCounters.in_ring_queued,1,__ATOMIC_RELAXED);
		self->fWorker->kick();
	} else __atomic_add_fetch(&self->fCounters.in_ring_dropped,1,__ATOMIC_RELAXED);
}

void
RTW8733USB::work(void *context)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(context);
	if (__atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) return;
	if (__atomic_load_n(&self->fFamily,__ATOMIC_ACQUIRE) == NULL) {
		if (!r33_start_ready(&self->fStart,r33_now_ms())) return;
		int error = self->run();
		if (self->fDataProblem) {
			r33_start_result(&self->fStart,EINVAL,r33_now_ms());
			return;
		}
		if (error != 0) self->cleanup();
		r33_start_result(&self->fStart,error,r33_now_ms());
		if (error != 0) return;
	}
	uint32_t receive_error = __atomic_exchange_n(&self->fReceiveError,0,__ATOMIC_ACQ_REL);
	if (receive_error != 0) {
		self->fRawError = receive_error;
		r33_family_fault(self->fFamily,EIO);
	}
	r33_family_work(self->fFamily);
	for (unsigned n = 0; n < R33_RX_SLOTS; ++n) {
		const struct r33_rx_slot *slot = r33_rx_peek(self->fRing);
		if (slot == NULL) break;
		uint64_t current = __atomic_load_n(&self->fInputEpoch.current,__ATOMIC_ACQUIRE);
		if (slot->epoch != current || slot->frequency == 0 ||
		    (slot->timed && self->fReceiveClockEpoch != current)) r33_family_events(self->fFamily,slot);
		else r33_family_input_since(self->fFamily,slot,self->fReceiveClock);
		r33_rx_pop(self->fRing);
	}
	if (r33_rx_peek(self->fRing) != NULL) self->fWorker->kick();
	if (self->fRxQueue && __atomic_load_n(&self->fReceiveFrequency,__ATOMIC_ACQUIRE) != 0) self->sampleReceive();
	self->capture();
	self->sampleHealth();
	self->snapshotStats();
	self->fWorker->setInterval(__atomic_load_n(&self->fReceiveFrequency,__ATOMIC_ACQUIRE) == 0 ? 1000 :
	    r33_family_held(self->fFamily) ? 20 : 100);
}

void
RTW8733USB::kick(void *context)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(context);
	if (!__atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) self->fWorker->kick();
}

int
RTW8733USB::switchChannel(uint16_t frequency)
{
	if (__atomic_load_n(&fReceiveFrequency,__ATOMIC_ACQUIRE) != 0) {
		int error = receiveQueue(R33_RECEIVE_PAUSE);
		if (error != 0) return error;
	}
	r33_budget(fHardware,5000);
	bool first = fHardware->frequency == 0;
	int error = r33_radio_channel(fHardware,frequency,20);
	if (error == 0 && first)
		IOLog("RTW8733BU: channel ready freq=%u tries=%u\n",frequency,fHardware->channel.attempts);
	if (error == 0 && first)
		IOLog("RTW8733BU: prep mode=%08x A0=%05x/%05x\n",fHardware->channel.prepared_mode,
		    fHardware->channel.initial_a0,fHardware->channel.prepared_a0);
	return error;
}

int
RTW8733USB::channel(void *context,uint16_t frequency)
{
	return static_cast<RTW8733USB *>(context)->switchChannel(frequency);
}

int
RTW8733USB::startInput(void)
{
	if (fRxQueue) return 0;
	r33_rx_epoch_forget(&fInputEpoch);
	IOReturn result = fUSB->clearHalt(fIn);
	__atomic_store_n(&fCounters.in_clear_status,(uint32_t)result,__ATOMIC_RELAXED);
	if (result == kIOReturnSuccess) {
		__atomic_add_fetch(&fCounters.in_starts,1,__ATOMIC_RELAXED);
		fInputBaseCallbacks = __atomic_load_n(&fCounters.in_completed,__ATOMIC_RELAXED);
		result = fUSB->startBulkQueue(fIn,R33_RX_BLOCK,R33_RX_TRANSFERS,this,received);
		__atomic_store_n(&fCounters.in_start_status,(uint32_t)result,__ATOMIC_RELAXED);
	}
	if (result != kIOReturnSuccess) {
		__atomic_add_fetch(&fCounters.in_start_failed,1,__ATOMIC_RELAXED);
		fRawError = (uint32_t)result;
		return EIO;
	}
	fRxQueue = true; ++fQueues; fInputStarted = r33_now_ms();
	__atomic_add_fetch(&fCounters.in_armed,4,__ATOMIC_RELAXED);
	return 0;
}

void
RTW8733USB::sampleInputStop(bool after)
{
	int saved_error = fHardware->error;
	uint16_t saved_register = fHardware->failed_register;
	uint64_t saved_deadline = fHardware->deadline;
	uint32_t saved_usb = fRawError;
	unsigned index = after ? 2 : 0;
	r33_budget(fHardware,100);
	fInputStopValues[index] = r33_read_reg(fHardware,0x284,4);
	fInputStopValues[index+1] = r33_read_reg(fHardware,0x11c,4);
	fInputStopErrors[after ? 1 : 0] = (uint32_t)fHardware->error;
	fHardware->error = saved_error; fHardware->failed_register = saved_register;
	fHardware->deadline = saved_deadline; fRawError = saved_usb;
}

int
RTW8733USB::stopInput(void)
{
	if (!fRxQueue) return 0;
	fInputStopTime = r33_now_ms(); fInputStopAge = fInputStopTime-fInputStarted;
	fInputStopFrequency = fHardware->frequency;
	fInputStopCallbacks = __atomic_load_n(&fCounters.in_completed,__ATOMIC_RELAXED)-fInputBaseCallbacks;
	if (__atomic_load_n(&fDebugSampling,__ATOMIC_ACQUIRE)) sampleInputStop(false);
	__atomic_add_fetch(&fCounters.in_stops,1,__ATOMIC_RELAXED);
	IOReturn result = fUSB->stopBulkQueue(fIn);
	__atomic_store_n(&fCounters.in_stop_status,(uint32_t)result,__ATOMIC_RELAXED);
	fRxQueue = false; --fQueues;
	if (__atomic_load_n(&fDebugSampling,__ATOMIC_ACQUIRE)) sampleInputStop(true);
	if (result != kIOReturnSuccess && result != kIOReturnNotFound) {
		__atomic_add_fetch(&fCounters.in_stop_failed,1,__ATOMIC_RELAXED);
		fRawError = (uint32_t)result;
		return EIO;
	}
	return 0;
}

int
RTW8733USB::receiveQueue(enum r33_receive_action action)
{
	r33_rx_epoch_publish(&fInputEpoch,0,r33_now_ms());
	uint32_t previous_frequency = __atomic_exchange_n(&fReceiveFrequency,0,__ATOMIC_ACQ_REL);
	if (fHardware == NULL || !fHardware->radio_ready) return action == R33_RECEIVE_START ? ENODEV : 0;
	if (action == R33_RECEIVE_PAUSE && previous_frequency == 2412 && fRxQueue) sampleReceive(true);
	r33_budget(fHardware,2000);
	if (action != R33_RECEIVE_START) {
		int setup_error = 0;
		if (action == R33_RECEIVE_STOP && !fRxQueue) setup_error = startInput();
		if (action == R33_RECEIVE_PAUSE) __atomic_add_fetch(&fCounters.in_pauses,1,__ATOMIC_RELAXED);
		int error = r33_radio_rx(fHardware,false);
		if (error == 0) error = setup_error;
		if (action == R33_RECEIVE_STOP) {
			int stopped = stopInput();
			if (error == 0) error = stopped;
		}
		if (fRing != NULL) {
			const struct r33_rx_slot *slot;
			while ((slot = r33_rx_peek(fRing)) != NULL) {
				if (fFamily != NULL) r33_family_events(fFamily,slot);
				r33_rx_pop(fRing);
			}
			r33_rx_purge(fRing);
		}
		return error;
	}
	if (__atomic_load_n(&fClosing,__ATOMIC_ACQUIRE) || fHardware->frequency == 0 || fRing == NULL)
		return ENXIO;
	r33_rx_epoch_publish(&fInputEpoch,fHardware->frequency,r33_now_ms());
	uint64_t epoch = __atomic_load_n(&fInputEpoch.current,__ATOMIC_ACQUIRE);
	if (epoch != fReceiveClockEpoch) {
		uint32_t enabled = r33_read_reg(fHardware,0x577,1);
		uint32_t clock = r33_read_reg(fHardware,0x568,4);
		if (fHardware->error != 0) return fHardware->error;
		if ((enabled & 8) == 0) return ENOTSUP;
		fReceiveClock = clock; fReceiveClockEpoch = epoch;
	}
	int error = startInput();
	if (error != 0) {
		__atomic_store_n(&fReceiveFrequency,0,__ATOMIC_RELEASE);
		return error;
	}
	__atomic_store_n(&fReceiveFrequency,fHardware->frequency,__ATOMIC_RELEASE);
	fReceiveBeginTime = 0;
	if (fHardware->frequency == 2412 && __atomic_load_n(&fDebugSampling,__ATOMIC_ACQUIRE)) {
		uint32_t original_usb = fRawError;
		(void)r33_receive_read(fHardware,&fReceiveBegin,true);
		fReceiveBeginTime = r33_now_ms(); fRawError = original_usb;
	}
	error = r33_radio_rx(fHardware,true);
	if (error != 0) (void)receiveQueue(R33_RECEIVE_STOP);
	else {
		sampleReceive();
		if (!fLoggedRX) {
			IOLog("RTW8733BU: RX queue ep=%02x freq=%u\n",fIn,fHardware->frequency);
			IOLog("RTW8733BU: RX bytes=%u buffers=4 packet=%u\n",R33_RX_BLOCK,fInMaxPacket);
			fLoggedRX = true;
		}
	}
	return error;
}

int
RTW8733USB::receive(void *context,enum r33_receive_action action)
{
	return static_cast<RTW8733USB *>(context)->receiveQueue(action);
}

void *
RTW8733USB::allocate(void *context,size_t size)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(context);
	void *memory = IOMallocZero(size);
	if (memory != NULL) ++self->fAllocations;
	return memory;
}

void
RTW8733USB::releaseMemory(void *context,void *memory,size_t size)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(context);
	if (memory != NULL) { IOFree(memory,size); --self->fAllocations; }
}

void
RTW8733USB::radioReadback(void)
{
	if (fHardware->rf_a0_present)
		IOLog("RTW8733BU: RF init A0 want=%05x loaded=%05x ready=%05x\n",fHardware->rf_a0_expected,
		    fHardware->rf_a0_loaded,fHardware->rf_a0_ready);
	if (fHardware->rf_b1_present)
		IOLog("RTW8733BU: RF init B1 want=%05x got=%05x\n",fHardware->rf_b1_expected,fHardware->rf_b1_loaded);
	IOLog("RTW8733BU: RF init wire=%08x\n",fHardware->rf_wire);
}

void
RTW8733USB::failure(void *context,const char *stage,int error)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(context);
	IOLog("RTW8733BU: %s failed error=%d\n",stage,error);
	IOLog("RTW8733BU: reg=%04x usb=%08x\n",self->fHardware->failed_register,self->fRawError);
	struct r33_channel_diagnostic *d = &self->fHardware->channel;
	if (strcmp(stage,"station worker") != 0 || error != ETIMEDOUT ||
	    self->fHardware->failed_register != 0x3f14 || d->error != ETIMEDOUT || d->phase != 2) return;
	r33_radio_snapshot(self->fHardware);
	IOLog("RTW8733BU: channel=%u phase=%u tries=%u\n",d->frequency,d->phase,d->attempts);
	IOLog("RTW8733BU: prep mode=%08x A0=%05x/%05x\n",d->prepared_mode,d->initial_a0,d->prepared_a0);
	IOLog("RTW8733BU: RF18 want=%05x A=%05x B=%05x\n",d->expected18,d->a18,d->b18);
	IOLog("RTW8733BU: C5 before=%05x after=%05x\n",d->initial_c5,d->last_c5);
	IOLog("RTW8733BU: RF mode=%05x gate=%05x\n",d->rf0,d->rf5);
	IOLog("RTW8733BU: synth A0=%05x DD=%05x\n",d->a0,d->dd);
	IOLog("RTW8733BU: BB before=%08x after=%08x\n",d->initial_mode,d->mode);
	IOLog("RTW8733BU: BB wire=%08x enable=%08x\n",d->wire,d->enable);
	IOLog("RTW8733BU: BB clock=%08x reset=%08x\n",d->clock,d->reset);
	IOLog("RTW8733BU: enable SYS=%02x RF=%02x/%02x\n",d->sys,d->rf_control_a,d->rf_control_b);
	IOLog("RTW8733BU: snapshot error=%d\n",d->read_error);
}

uint64_t
RTW8733USB::inputTime(void *context)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(context);
	return __atomic_load_n(&self->fCounters.in_last_callback_ms,__ATOMIC_RELAXED);
}

int
RTW8733USB::recover(void *context)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(context);
	IOLog("RTW8733BU: station recovery\n");
	(void)self->receiveQueue(R33_RECEIVE_STOP);
	int error = 0;
	for (unsigned i = 0; i < self->fOutCount; ++i) {
		if (!self->fOutQueues[i]) continue;
		IOReturn result = self->fUSB->stopBulkQueue(self->fOuts[i]);
		self->fOutQueues[i] = false; --self->fQueues;
		if (result != kIOReturnSuccess && result != kIOReturnNotFound) {
			self->fRawError = result;
			if (error == 0) error = EIO;
		}
	}
	self->fQueue = false;
	if (__atomic_exchange_n(&self->fPending,0,__ATOMIC_ACQ_REL) != 0) ++self->fCancelled;
	if (error != 0) return error;
	__atomic_store_n(&self->fReceiveError,0,__ATOMIC_RELEASE);
	struct r33_firmware firmware;
	error = r33_firmware_validate(self->fFirmwareBytes,self->fFirmwareLength,self->fHardware->cut,&firmware);
	if (error != 0) return error;
	self->fHardware->radio_ready = self->fHardware->tx_enabled = false;
	self->fHardware->frequency = 0;
	self->fReceiveClockEpoch = 0; self->fReceiveClock = 0;
	r33_budget(self->fHardware,2000);
	if (r33_power(self->fHardware,false) == ENXIO) return ENXIO;
	r33_budget(self->fHardware,10000);
	error = r33_power(self->fHardware,true);
	if (error != 0) return error;
	for (unsigned i = 0; i < self->fOutCount; ++i) {
		IOReturn result = self->fUSB->clearHalt(self->fOuts[i]);
		if (result == kIOReturnSuccess)
			result = self->fUSB->startBulkQueue(self->fOuts[i],16384,1,self,completed);
		if (result != kIOReturnSuccess) { self->fRawError = result; return EIO; }
		self->fOutQueues[i] = true; ++self->fQueues;
	}
	self->fQueue = true;
	self->fRawError = 0;
	r33_budget(self->fHardware,30000);
	error = r33_download(self->fHardware,&firmware);
	if (error == 0) error = r33_radio_setup(self->fHardware);
	self->radioReadback();
	if (error == 0) error = r33_station_setup(self->fHardware);
	return error;
}

void
RTW8733USB::lockState(void *context)
{
	IOLockLock(static_cast<RTW8733USB *>(context)->fStateLock);
}

void
RTW8733USB::unlockState(void *context)
{
	IOLockUnlock(static_cast<RTW8733USB *>(context)->fStateLock);
}

void
RTW8733USB::capture(void)
{
	uint32_t requested = 1;
	if (!__atomic_compare_exchange_n(&fDumpState,&requested,2,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
	r33_budget(fHardware,6000);
	fDumpError = r33_reference_dump(fHardware,fDumpBuffer,dumpCapacity,&fDumpLength);
	requested = 2;
	if (!__atomic_compare_exchange_n(&fDumpState,&requested,3,false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE))
		__atomic_store_n(&fDumpState,0,__ATOMIC_RELEASE);
}

int
RTW8733USB::referenceDump SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg2;
	RTW8733USB *self = static_cast<RTW8733USB *>(arg1);
	if ((req->p == NULL || proc_suser(req->p) != 0)) return EPERM;
	if (req->newptr != USER_ADDR_NULL) return EPERM;
	if (self == NULL || __atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) return ENXIO;
	if (req->oldptr == USER_ADDR_NULL) {
		int size_error = SYSCTL_OUT(req,NULL,dumpCapacity);
		return size_error == EAGAIN ? EBUSY : size_error;
	}
	uint32_t idle = 0;
	if (!__atomic_compare_exchange_n(&self->fDumpState,&idle,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return EBUSY;
	self->fWorker->kick();
	uint64_t deadline = r33_now_ms()+12000;
	int error = 0;
	while (__atomic_load_n(&self->fDumpState,__ATOMIC_ACQUIRE) != 3) {
		if (__atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) { error = ENXIO; break; }
		if (r33_now_ms() >= deadline) { error = ETIMEDOUT; break; }
		IOSleep(1);
	}
	if (error == 0) {
		error = self->fDumpError;
		if (error == 0) error = SYSCTL_OUT(req,self->fDumpBuffer,self->fDumpLength);
		__atomic_store_n(&self->fDumpState,0,__ATOMIC_RELEASE);
	} else {
		uint32_t state = __atomic_load_n(&self->fDumpState,__ATOMIC_ACQUIRE);
		while (state == 1 || state == 2 || state == 3) {
			uint32_t replacement = state == 2 ? 4 : 0;
			if (__atomic_compare_exchange_n(&self->fDumpState,&state,replacement,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) break;
		}
	}
	return error == EAGAIN ? EBUSY : error;
}

UInt32
RTW8733USB::outputPacket(mbuf_t packet,void *parameter)
{
	__atomic_add_fetch(&fCounters.stack_output,1,__ATOMIC_RELAXED);
	UInt32 result = PIE80211Controller::outputPacket(packet,parameter);
	if (result == kIOReturnOutputDropped) __atomic_add_fetch(&fCounters.stack_dropped,1,__ATOMIC_RELAXED);
	if (result == kIOReturnOutputStall) __atomic_add_fetch(&fCounters.stack_stalled,1,__ATOMIC_RELAXED);
	return result;
}

void
RTW8733USB::sampleReceive(bool dwell)
{
	if (!__atomic_load_n(&fDebugSampling,__ATOMIC_ACQUIRE)) return;
	uint64_t now = r33_now_ms();
	if (!dwell && fRegisterTime != 0 && now-fRegisterTime < 1000) return;
	uint32_t original_usb = fRawError,previous_fifo = fRegisterSample.values[12];
	bool previous_valid = fRegisterTime != 0 && fRegisterSample.error == 0;
	if (dwell) {
		fDwellBegin = fReceiveBegin; fDwellBeginTime = fReceiveBeginTime;
		(void)r33_receive_read(fHardware,&fDwellSample,false); fDwellTime = now; ++fDwellSamples;
		if (fDwellBeginTime != 0 && fDwellBegin.error == 0 && fDwellSample.error == 0 &&
		    (fDwellSample.values[35] != fDwellBegin.values[35] || fDwellSample.values[37] != fDwellBegin.values[37])) ++fDwellCRC;
	} else {
		(void)r33_receive_read(fHardware,&fRegisterSample,false); fRegisterTime = now;
		if (previous_valid && fRegisterSample.error == 0 && previous_fifo != fRegisterSample.values[12]) ++fFIFOChanges;
	}
	fRawError = original_usb;
}

void
RTW8733USB::sampleHealth(void)
{
	if (!fHardware->radio_ready || (fHealth.taken_ms != 0 && r33_now_ms()-fHealth.taken_ms < 10000)) return;
	uint32_t original_usb = fRawError;
	(void)r33_health_read(fHardware,&fHealth);
	fRawError = original_usb;
	r33_family_health(fFamily,&fHealth);
}

void
RTW8733USB::snapshotStats(void)
{
	struct r33_stats_snapshot snapshot = {};
	r33_family_snapshot(fFamily,&snapshot.worker,&snapshot.rx);
#define COPY_USB(name) snapshot.usb.name = __atomic_load_n(&fCounters.name,__ATOMIC_RELAXED);
	R33_USB_FIELDS(COPY_USB)
#undef COPY_USB
	snapshot.in_endpoint = fIn;
	snapshot.rx_queue = fRxQueue;
	snapshot.in_max_packet = fInMaxPacket;
	snapshot.receive_clock = fReceiveClock;
	snapshot.receive_clock_epoch = fReceiveClockEpoch;
	snapshot.input_started = fInputStarted;
	snapshot.input_stop_time = fInputStopTime;
	snapshot.input_stop_frequency = fInputStopFrequency;
	snapshot.input_stop_age = fInputStopAge;
	snapshot.input_stop_callbacks = fInputStopCallbacks;
	memcpy(snapshot.input_stop_values,fInputStopValues,sizeof(fInputStopValues));
	memcpy(snapshot.input_stop_errors,fInputStopErrors,sizeof(fInputStopErrors));
	snapshot.register_time = fRegisterTime;
	snapshot.register_sample = fRegisterSample;
	snapshot.dwell_time = fDwellTime;
	snapshot.dwell_sample = fDwellSample;
	snapshot.dwell_begin_time = fDwellBeginTime;
	snapshot.dwell_begin = fDwellBegin;
	snapshot.dwell_samples = fDwellSamples;
	snapshot.dwell_crc = fDwellCRC;
	snapshot.fifo_changes = fFIFOChanges;
	snapshot.receive_frequency = __atomic_load_n(&fReceiveFrequency,__ATOMIC_ACQUIRE);
	snapshot.debug_sampling = __atomic_load_n(&fDebugSampling,__ATOMIC_ACQUIRE) != 0;
	snapshot.ring_dropped = fRing != NULL ? __atomic_load_n(&fRing->dropped,__ATOMIC_RELAXED) : 0;
	snapshot.health = fHealth;
	snapshot.sample_ms = r33_now_ms();
	IOLockLock(fStateLock);
	fStatsSnapshot = snapshot;
	IOLockUnlock(fStateLock);
}

IOReturn
RTW8733USB::statisticsNodes(OSObject *owner,void *data,void *,void *,void *)
{
	RTW8733USB *self = static_cast<RTW8733USB *>(owner);
	if (__atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) return ENXIO;
	return self->driverCommand(PIE80211_CMD_NODES,data,sizeof(struct pie80211_nodes));
}

int
RTW8733USB::statistics SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg2;
	RTW8733USB *self = static_cast<RTW8733USB *>(arg1);
	if (req->newptr != USER_ADDR_NULL) return EPERM;
	if (self == NULL || __atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) return ENXIO;
	if (req->oldptr == USER_ADDR_NULL) {
		int error = SYSCTL_OUT(req,NULL,R33_STATS_CAP);
		return error == EAGAIN ? EBUSY : error;
	}
	char *text = static_cast<char *>(IOMalloc(R33_STATS_CAP));
	if (text == NULL) return ENOMEM;
	struct r33_stats_snapshot *snapshot = static_cast<r33_stats_snapshot *>(IOMalloc(sizeof(*snapshot)));
	if (snapshot == NULL) { IOFree(text,R33_STATS_CAP); return ENOMEM; }
	IOLockLock(self->fStateLock);
	*snapshot = self->fStatsSnapshot;
	IOLockUnlock(self->fStateLock);
	size_t length = 0;
	int error = r33_stats_format(snapshot,text,R33_STATS_CAP,&length);
	IOFree(snapshot,sizeof(*snapshot));
	struct pie80211_nodes *nodes = static_cast<struct pie80211_nodes *>(IOMallocZero(sizeof(*nodes)));
	if (error == 0 && nodes == NULL) error = ENOMEM;
	if (error == 0) {
		int result = EBUSY;
		if (self->fStatsGate != NULL) {
			IOReturn status = self->fStatsGate->attemptAction(statisticsNodes,nodes);
			if (status >= 0) result = (int)status;
		}
		size_t used = length-1;
		error = r33_stats_append(text,R33_STATS_CAP,&used,"cached_networks_error",(uint32_t)result,false);
		if (error == 0) error = r33_stats_append(text,R33_STATS_CAP,&used,"cached_networks",nodes->count,false);
		length = used+1;
	}
	if (nodes != NULL) { memset(nodes,0,sizeof(*nodes)); IOFree(nodes,sizeof(*nodes)); }
	if (error == 0) error = SYSCTL_OUT(req,text,length);
	IOFree(text,R33_STATS_CAP);
	return error == EAGAIN ? EBUSY : error;
}

int
RTW8733USB::debugSampling SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg2;
	RTW8733USB *self = static_cast<RTW8733USB *>(arg1);
	if (self == NULL || __atomic_load_n(&self->fClosing,__ATOMIC_ACQUIRE)) return ENXIO;
	if (req->newptr != USER_ADDR_NULL && (req->p == NULL || proc_suser(req->p) != 0)) return EPERM;
	int value = (int)__atomic_load_n(&self->fDebugSampling,__ATOMIC_ACQUIRE);
	int error = SYSCTL_OUT(req,&value,sizeof(value));
	if (error != 0 || req->newptr == USER_ADDR_NULL) return error;
	error = SYSCTL_IN(req,&value,sizeof(value));
	if (error != 0) return error;
	if (value != 0 && value != 1) return EINVAL;
	__atomic_store_n(&self->fDebugSampling,(uint32_t)value,__ATOMIC_RELEASE);
	self->fWorker->kick();
	return 0;
}
