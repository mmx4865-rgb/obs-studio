/******************************************************************************
    Binary interface of ASIO 2 drivers on 64-bit Windows, written from the
    published interface description (no SDK source is included). Only what the
    host needs. "ASIO" is a trademark of Steinberg Media Technologies GmbH.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.
******************************************************************************/
#pragma once

#include <windows.h>
#include <unknwn.h>

typedef long ASIOBool;
typedef long ASIOError;
typedef long ASIOSampleType;
typedef double ASIOSampleRate;

struct ASIOSamples {
	unsigned long hi, lo;
};
struct ASIOTimeStamp {
	unsigned long hi, lo;
};

enum {
	ASE_OK = 0,
	ASE_SUCCESS = 0x3f4847a0,
	ASE_NotPresent = -1000,
	ASE_HWMalfunction,
	ASE_InvalidParameter,
	ASE_InvalidMode,
	ASE_SPNotAdvancing,
	ASE_NoClock,
	ASE_NoMemory
};

enum {
	kAsioSelectorSupported = 1,
	kAsioEngineVersion,
	kAsioResetRequest,
	kAsioBufferSizeChange,
	kAsioResyncRequest,
	kAsioLatenciesChanged,
	kAsioSupportsTimeInfo,
	kAsioSupportsTimeCode,
	kAsioMMCCommand,
	kAsioSupportsInputMonitor,
	kAsioSupportsInputGain,
	kAsioSupportsInputMeter,
	kAsioSupportsOutputGain,
	kAsioSupportsOutputMeter,
	kAsioOverload
};

struct ASIOClockSource {
	long index;
	long associatedChannel;
	long associatedGroup;
	ASIOBool isCurrentSource;
	char name[32];
};

struct ASIOChannelInfo {
	long channel;
	ASIOBool isInput;
	ASIOBool isActive;
	long channelGroup;
	ASIOSampleType type;
	char name[32];
};

struct ASIOBufferInfo {
	ASIOBool isInput;
	long channelNum;
	void *buffers[2];
};

struct ASIOTime; /* only passed through */

struct ASIOCallbacks {
	void (*bufferSwitch)(long doubleBufferIndex, ASIOBool directProcess);
	void (*sampleRateDidChange)(ASIOSampleRate sRate);
	long (*asioMessage)(long selector, long value, void *message, double *opt);
	ASIOTime *(*bufferSwitchTimeInfo)(ASIOTime *params, long doubleBufferIndex, ASIOBool directProcess);
};

/* Method order is the driver ABI. */
struct IASIO : public IUnknown {
	virtual ASIOBool init(void *sysHandle) = 0;
	virtual void getDriverName(char *name) = 0;
	virtual long getDriverVersion() = 0;
	virtual void getErrorMessage(char *string) = 0;
	virtual ASIOError start() = 0;
	virtual ASIOError stop() = 0;
	virtual ASIOError getChannels(long *numInputChannels, long *numOutputChannels) = 0;
	virtual ASIOError getLatencies(long *inputLatency, long *outputLatency) = 0;
	virtual ASIOError getBufferSize(long *minSize, long *maxSize, long *preferredSize, long *granularity) = 0;
	virtual ASIOError canSampleRate(ASIOSampleRate sampleRate) = 0;
	virtual ASIOError getSampleRate(ASIOSampleRate *sampleRate) = 0;
	virtual ASIOError setSampleRate(ASIOSampleRate sampleRate) = 0;
	virtual ASIOError getClockSources(ASIOClockSource *clocks, long *numSources) = 0;
	virtual ASIOError setClockSource(long reference) = 0;
	virtual ASIOError getSamplePosition(ASIOSamples *sPos, ASIOTimeStamp *tStamp) = 0;
	virtual ASIOError getChannelInfo(ASIOChannelInfo *info) = 0;
	virtual ASIOError createBuffers(ASIOBufferInfo *bufferInfos, long numChannels, long bufferSize,
					ASIOCallbacks *callbacks) = 0;
	virtual ASIOError disposeBuffers() = 0;
	virtual ASIOError controlPanel() = 0;
	virtual ASIOError future(long selector, void *opt) = 0;
	virtual ASIOError outputReady() = 0;
};
