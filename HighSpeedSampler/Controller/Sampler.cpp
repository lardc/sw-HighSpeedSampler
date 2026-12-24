// Headers
//
#include "stdafx.h"
#include "Sampler.h"
#include "Info.h"

// Includes
//
#include "Global.h"
#include "Logic.h"
#include "Platform/Constraints.h"
#include "Platform/DeviceObjectDictionary.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>

static float SAMPLER_GetRangeCoeff(PS2000A_RANGE Range);

// Variables
//
static int16_t VHandler, IHandler;
static SamplerAdcLimits CurrentLimits, VoltageLimits;
static uint32_t CaptureSamples;
static bool SamplingVDone = false, SamplingIDone = false;
static std::mutex CaptureLock;
static uintptr_t CaptureId;
static PICO_STATUS CaptureStatus = PICO_OK;
static PS2000A_RANGE SavedVRange = SAMPLING_DEFAULT_RANGE, SavedIRange = SAMPLING_DEFAULT_RANGE;

static PS2000A_RANGE TriggerRange;
static int TriggerRangeMv, TriggerThresholdMv;
static PS2000A_THRESHOLD_DIRECTION TriggerEdge;

// Functions
//
PICO_STATUS SAMPLER_OpenX(const char *SerialNumber, int16_t *Handler, PICO_STATUS *OpenStatus)
{
	if (DIAG_EMULATE_SCOPES)
	{
		*Handler = 0;
		return PICO_OK;
	}

	*OpenStatus = ps2000aOpenUnit(Handler, (int8_t *)SerialNumber);
	return *OpenStatus;
}
//----------------------------------------------

PICO_STATUS SAMPLER_Open(const char *ScopeSerialVoltage, const char *ScopeSerialCurrent, PICO_STATUS *VOpenStatus, PICO_STATUS *IOpenStatus)
{
	PICO_STATUS ret_val = PICO_OK;
	VHandler = IHandler = -1;

	if (!DIAG_EMULATE_SCOPES && (!ScopeSerialCurrent || !*ScopeSerialCurrent ||
		(!SCOPE_CURRENT_ONLY && (!ScopeSerialVoltage || !*ScopeSerialVoltage ||
			strcmp(ScopeSerialCurrent, ScopeSerialVoltage) == 0))))
	{
		*VOpenStatus = *IOpenStatus = PICO_INVALID_PARAMETER;
		InfoPrint(IP_Err, "Check scope serial numbers: each active scope requires a distinct serial");
		return PICO_INVALID_PARAMETER;
	}

	if (SCOPE_CURRENT_ONLY || (ret_val = SAMPLER_OpenX(ScopeSerialVoltage, &VHandler, VOpenStatus)) == PICO_OK)
	{
		ret_val = SAMPLER_OpenX(ScopeSerialCurrent, &IHandler, IOpenStatus);
		if (ret_val != PICO_OK && VHandler >= 0)
		{
			PICO_STATUS close_status = DIAG_EMULATE_SCOPES ? PICO_OK : ps2000aCloseUnit(VHandler);
			if (close_status == PICO_OK)
				VHandler = -1;
		}
	}

	return ret_val;
}
//----------------------------------------------

void SAMPLER_GetHandlers(int16_t* Voltage, int16_t* Current)
{
	*Voltage = VHandler;
	*Current = IHandler;
}
//----------------------------------------------

static PICO_STATUS SAMPLER_CheckTimebase(int16_t handler, int32_t samples)
{
	float intervalNs = 0;
	int32_t maxSamples = 0;
	PICO_STATUS status = ps2000aGetTimebase2(handler, SAMPLING_TIME_BASE, samples, &intervalNs, 1, &maxSamples, 0);
	if (status != PICO_OK)
		return status;
	if (fabsf(intervalNs - SAMPLING_TIME_FRACTION * 1000.0f) > 0.001f)
		return PICO_INVALID_TIMEBASE;
	return maxSamples < samples ? PICO_TOO_MANY_SAMPLES : PICO_OK;
}

static PICO_STATUS SAMPLER_ConfigureSamplingRate(int32_t samples)
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS status = SCOPE_CURRENT_ONLY ? PICO_OK : SAMPLER_CheckTimebase(VHandler, samples);
	return status == PICO_OK ? SAMPLER_CheckTimebase(IHandler, samples) : status;
}
//----------------------------------------------

static bool SAMPLER_LoadTrigger()
{
	// Legacy tables have zero in the reserved range register.
	const int configuredRange = DataTable[REG_TRIGGER_RANGE];
	const int rangeMv = configuredRange ? configuredRange : TRIGGER_RANGE_DEF;
	const int thresholdMv = configuredRange ? (int16_t)DataTable[REG_TRIGGER_LEVEL] : TRIGGER_LEVEL_DEF;
	const int edge = configuredRange ? DataTable[REG_TRIGGER_EDGE] : TRIGGER_EDGE_DEF;
	if (edge > 1 || abs(thresholdMv) >= rangeMv)
		return false;

	// Use the exact B range, without the measurement channel's safety factor.
	for (int i = PS2000A_20MV; i <= PS2000A_20V; ++i)
	{
		PS2000A_RANGE range = (PS2000A_RANGE)i;
		if (lroundf(SAMPLER_GetRangeCoeff(range) * 1000.0f) == rangeMv)
		{
			TriggerEdge = edge ? PS2000A_FALLING : PS2000A_RISING;
			TriggerRange = range;
			TriggerRangeMv = rangeMv;
			TriggerThresholdMv = thresholdMv;
			return true;
		}
	}
	return false;
}

const SamplerAdcLimits& SAMPLER_GetCurrentLimits()
{
	return CurrentLimits;
}

const SamplerAdcLimits& SAMPLER_GetVoltageLimits()
{
	return VoltageLimits;
}

static PICO_STATUS SAMPLER_ReadLimits(int16_t handler, SamplerAdcLimits& limits)
{
	PICO_STATUS status = ps2000aMinimumValue(handler, &limits.minimum);
	if (status != PICO_OK)
		return status;
	status = ps2000aMaximumValue(handler, &limits.maximum);
	if (status != PICO_OK)
		return status;
	return limits.minimum < 0 && limits.maximum > 0 ? PICO_OK : PICO_INVALID_PARAMETER;
}

static PICO_STATUS SAMPLER_ConfigureTriggerX(int16_t handler, const SamplerAdcLimits& limits)
{
	const int limit = TriggerThresholdMv < 0 ? -(int)limits.minimum : limits.maximum;
	int16_t level = (int16_t)lroundf((float)TriggerThresholdMv * limit / TriggerRangeMv);
	return ps2000aSetSimpleTrigger(handler, 1, TRIGGER_SOURCE, level, TriggerEdge, 0, 0);
}

static PICO_STATUS SAMPLER_ConfigureTrigger()
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS status = SCOPE_CURRENT_ONLY ? PICO_OK : SAMPLER_ConfigureTriggerX(VHandler, VoltageLimits);
	return status == PICO_OK ? SAMPLER_ConfigureTriggerX(IHandler, CurrentLimits) : status;
}
//----------------------------------------------

PICO_STATUS SAMPLER_Init()
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS ret_val = SAMPLER_ReadLimits(IHandler, CurrentLimits);
	if (ret_val != PICO_OK)
		return ret_val;
	if (!SCOPE_CURRENT_ONLY && (ret_val = SAMPLER_ReadLimits(VHandler, VoltageLimits)) != PICO_OK)
		return ret_val;

	if ((ret_val = SAMPLER_ConfigureChannels(SAMPLING_DEFAULT_RANGE, SAMPLING_DEFAULT_RANGE)) == PICO_OK)
		if ((ret_val = SAMPLER_ConfigureSamplingRate(LOGIC_GetSamplingSamples())) == PICO_OK)
			return SAMPLER_ConfigureTrigger();
	
	return ret_val;
}
//----------------------------------------------

PS2000A_RANGE SAMPLER_SelectRange(float Voltage)
{
	float v = (float)fabsf(Voltage * SAMPLING_SAFE_RANGE_RATIO);

	if (v < 0.02f)
		return PS2000A_20MV;
	else if (v < 0.05f)
		return PS2000A_50MV;
	else if (v < 0.1f)
		return PS2000A_100MV;
	else if (v < 0.2f)
		return PS2000A_200MV;
	else if (v < 0.5f)
		return PS2000A_500MV;
	else if (v < 1.0f)
		return PS2000A_1V;
	else if (v < 2.0f)
		return PS2000A_2V;
	else if (v < 5.0f)
		return PS2000A_5V;
	else if (v < 10.0f)
		return PS2000A_10V;
	else
		return PS2000A_20V;
}
//----------------------------------------------

PS2000A_RANGE SAMPLER_GetSavedVRange()
{
	return SavedVRange;
}
//----------------------------------------------

PS2000A_RANGE SAMPLER_GetSavedIRange()
{
	return SavedIRange;
}
//----------------------------------------------

static float SAMPLER_GetRangeCoeff(PS2000A_RANGE Range)
{
	switch (Range)
	{
		case PS2000A_20MV:
			return 0.02f;
		case PS2000A_50MV:
			return 0.05f;
		case PS2000A_100MV:
			return 0.1f;
		case PS2000A_200MV:
			return 0.2f;
		case PS2000A_500MV:
			return 0.5f;
		case PS2000A_1V:
			return 1.0f;
		case PS2000A_2V:
			return 2.0f;
		case PS2000A_5V:
			return 5.0f;
		case PS2000A_10V:
			return 10.0f;
		case PS2000A_20V:
		default:
			return 20.0f;
	}
}
//----------------------------------------------

float SAMPLER_GetVRangeCoeff()
{
	return SAMPLER_GetRangeCoeff(SavedVRange);
}
//----------------------------------------------

float SAMPLER_GetIRangeCoeff()
{
	return SAMPLER_GetRangeCoeff(SavedIRange);
}
//----------------------------------------------

PICO_STATUS SAMPLER_Close()
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS vStatus = SCOPE_CURRENT_ONLY ? PICO_OK : ps2000aCloseUnit(VHandler);
	PICO_STATUS iStatus = ps2000aCloseUnit(IHandler);
	return vStatus != PICO_OK ? vStatus : iStatus;
}
//----------------------------------------------

PICO_STATUS SAMPLER_ConfigureChannelsX(int16_t Handler, PS2000A_RANGE Range)
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS ret_val = PICO_OK;
	if ((ret_val = ps2000aSetChannel(Handler, SAMPLING_ACTIVE_CHANNEL, 1, PS2000A_DC, Range, 0)) == PICO_OK)
		ret_val = ps2000aSetChannel(Handler, TRIGGER_SOURCE, 1, PS2000A_DC, TriggerRange, 0);

	return ret_val;
}
//----------------------------------------------

PICO_STATUS SAMPLER_ConfigureChannels(PS2000A_RANGE VRange, PS2000A_RANGE IRange)
{
	PICO_STATUS ret_val = PICO_OK;

	if (!SAMPLER_LoadTrigger())
	{
		InfoPrint(IP_Err, "Invalid trigger settings in registers 47-49");
		return PICO_INVALID_PARAMETER;
	}

	SavedVRange = VRange;
	SavedIRange = IRange;

	if (SCOPE_CURRENT_ONLY || (ret_val = SAMPLER_ConfigureChannelsX(VHandler, VRange)) == PICO_OK)
		ret_val = SAMPLER_ConfigureChannelsX(IHandler, IRange);

	return ret_val;
}
//----------------------------------------------

void __stdcall SAMPLER_CallBack(int16_t Handler, PICO_STATUS status, void *pParameter)
{
	std::lock_guard<std::mutex> guard(CaptureLock);
	if (reinterpret_cast<uintptr_t>(pParameter) != CaptureId)
		return; // A cancelled block may complete after the next start.

	if (Handler == VHandler)
		SamplingVDone = true;
	else if (Handler == IHandler)
		SamplingIDone = true;
	else
		return;

	if (CaptureStatus == PICO_OK)
		CaptureStatus = status;
}
//----------------------------------------------

PICO_STATUS SAMPLER_ActivateSampling()
{
	CaptureSamples = LOGIC_GetSamplingSamples();
	void* context;
	{
		std::lock_guard<std::mutex> guard(CaptureLock);
		context = reinterpret_cast<void*>(++CaptureId);
		CaptureStatus = PICO_OK;
		SamplingVDone = SCOPE_CURRENT_ONLY || DIAG_EMULATE_SCOPES;
		SamplingIDone = DIAG_EMULATE_SCOPES;
	}
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS ret_val;
	ret_val = SAMPLER_ConfigureSamplingRate(CaptureSamples);
	if (ret_val != PICO_OK)
		return ret_val;

	// Re-arm B after the last channel configuration.
	ret_val = SAMPLER_ConfigureTrigger();
	if (ret_val != PICO_OK)
	{
		char message[256];
		sprintf_s(message, 256, "Channel B trigger setup failed: 0x%08x", ret_val);
		InfoPrint(IP_Err, message);
		return ret_val;
	}

	if (SCOPE_CURRENT_ONLY ||
		(ret_val = ps2000aRunBlock(VHandler, 0, CaptureSamples, SAMPLING_TIME_BASE, 1, NULL, 0, SAMPLER_CallBack, context)) == PICO_OK)
	{
		ret_val = ps2000aRunBlock(IHandler, 0, CaptureSamples, SAMPLING_TIME_BASE, 1, NULL, 0, SAMPLER_CallBack, context);
		if (ret_val != PICO_OK && !SCOPE_CURRENT_ONLY)
			ps2000aStop(VHandler);
	}

	return ret_val;
}
//----------------------------------------------

uint32_t SAMPLER_GetCaptureSamples()
{
	return CaptureSamples;
}
//----------------------------------------------

bool SAMPLING_Finished(PICO_STATUS* status)
{
	std::lock_guard<std::mutex> guard(CaptureLock);
	*status = CaptureStatus;
	return CaptureStatus != PICO_OK || (SamplingVDone && SamplingIDone);
}
//----------------------------------------------

PICO_STATUS SAMPLER_ConnectOutputBuffers(short *BufferI, unsigned int BufferILength, short *BufferV, unsigned int BufferVLength)
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS ret_val = PICO_OK;
	if (SCOPE_CURRENT_ONLY ||
		(ret_val = ps2000aSetDataBuffer(VHandler, SAMPLING_ACTIVE_CHANNEL, BufferV, BufferVLength, 0, PS2000A_RATIO_MODE_NONE)) == PICO_OK)
		ret_val = ps2000aSetDataBuffer(IHandler, SAMPLING_ACTIVE_CHANNEL, BufferI, BufferILength, 0, PS2000A_RATIO_MODE_NONE);

	return ret_val;
}
//----------------------------------------------

PICO_STATUS SAMPLER_GetValues(unsigned int *noOfSamples)
{
	if (DIAG_EMULATE_SCOPES)
	{
		*noOfSamples = 0;
		return PICO_OK;
	}

	const uint32_t requested = *noOfSamples;
	if (!SCOPE_CURRENT_ONLY)
	{
		uint32_t voltageSamples = requested;
		PICO_STATUS status = ps2000aGetValues(VHandler, 0, &voltageSamples, 1, PS2000A_RATIO_MODE_NONE, 0, NULL);
		if (status != PICO_OK)
			return status;
		if (voltageSamples != requested)
			return PICO_NO_SAMPLES_AVAILABLE;
	}

	PICO_STATUS status = ps2000aGetValues(IHandler, 0, noOfSamples, 1, PS2000A_RATIO_MODE_NONE, 0, NULL);
	if (status != PICO_OK)
		return status;
	return *noOfSamples == requested ? PICO_OK : PICO_NO_SAMPLES_AVAILABLE;
}
//----------------------------------------------

PICO_STATUS SAMPLER_Stop()
{
	// Ignore callbacks generated by an explicit stop, including synchronous cancellation.
	{
		std::lock_guard<std::mutex> guard(CaptureLock);
		++CaptureId;
		SamplingVDone = SamplingIDone = false;
		CaptureStatus = PICO_OK;
	}

	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS vStatus = SCOPE_CURRENT_ONLY ? PICO_OK : ps2000aStop(VHandler);
	PICO_STATUS iStatus = ps2000aStop(IHandler);
	return vStatus != PICO_OK ? vStatus : iStatus;
}
//----------------------------------------------
