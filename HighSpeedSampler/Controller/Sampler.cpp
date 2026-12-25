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

// Ascending full scales. A zero calibration address selects the identity polynomial.
static const SamplerRange Ranges[] =
{
	// Driver range    mV     Current      Voltage
	{ PS2000A_20MV,     20,   0,           0          },
	{ PS2000A_50MV,     50,   0,           0          },
	{ PS2000A_100MV,   100,   REG_I_3_P2,  0          },
	{ PS2000A_200MV,   200,   REG_I_4_P2,  0          },
	{ PS2000A_500MV,   500,   REG_I_5_P2,  REG_U_5_P2 },
	{ PS2000A_1V,     1000,   REG_I_6_P2,  REG_U_6_P2 },
	{ PS2000A_2V,     2000,   REG_I_7_P2,  REG_U_7_P2 },
	{ PS2000A_5V,     5000,   REG_I_8_P2,  REG_U_8_P2 },
	{ PS2000A_10V,   10000,   0,           REG_U_9_P2 },
	{ PS2000A_20V,   20000,   0,           0          }
};

// Variables
//
static int16_t VHandler, IHandler;
static SamplerAdcLimits CurrentLimits, VoltageLimits;
static uint32_t CaptureSamples;
static bool SamplingVDone = false, SamplingIDone = false;
static std::mutex CaptureLock;
static uintptr_t CaptureId;
static PICO_STATUS CaptureStatus = PICO_OK;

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

	const PICO_STATUS status = ps2000aOpenUnit(Handler, (int8_t *)SerialNumber);
	if (OpenStatus)
		*OpenStatus = status;
	return status;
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
		if (VOpenStatus)
			*VOpenStatus = PICO_INVALID_PARAMETER;
		if (IOpenStatus)
			*IOpenStatus = PICO_INVALID_PARAMETER;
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
	for (const auto& range : Ranges)
	{
		if (range.millivolts == rangeMv)
		{
			TriggerEdge = edge ? PS2000A_FALLING : PS2000A_RISING;
			TriggerRange = range.id;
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

	PICO_STATUS status = SAMPLER_ReadLimits(IHandler, CurrentLimits);
	if (status != PICO_OK)
		return status;
	if (!SCOPE_CURRENT_ONLY)
	{
		status = SAMPLER_ReadLimits(VHandler, VoltageLimits);
		if (status != PICO_OK)
			return status;
	}

	status = SAMPLER_ConfigureChannels(SAMPLING_DEFAULT_RANGE, SAMPLING_DEFAULT_RANGE);
	if (status != PICO_OK)
		return status;
	status = SAMPLER_ConfigureSamplingRate(LOGIC_GetSamplingSamples());
	if (status != PICO_OK)
		return status;
	return SAMPLER_ConfigureTrigger();
}
//----------------------------------------------

SamplerRange SAMPLER_SelectRange(float voltage)
{
	const float required = fabsf(voltage * SAMPLING_SAFE_RANGE_RATIO);
	for (const auto& range : Ranges)
		if (required < range.Volts())
			return range;
	return Ranges[_countof(Ranges) - 1];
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

bool SAMPLING_Finished(PICO_STATUS* status)
{
	std::lock_guard<std::mutex> guard(CaptureLock);
	*status = CaptureStatus;
	return CaptureStatus != PICO_OK || (SamplingVDone && SamplingIDone);
}
//----------------------------------------------

static PICO_STATUS SAMPLER_ReadChannel(int16_t handler)
{
	uint32_t received = CaptureSamples;
	PICO_STATUS status = ps2000aGetValues(handler, 0, &received, 1, PS2000A_RATIO_MODE_NONE, 0, NULL);
	if (status != PICO_OK)
		return status;
	return received == CaptureSamples ? PICO_OK : PICO_NO_SAMPLES_AVAILABLE;
}

PICO_STATUS SAMPLER_ReadBlock(int16_t* current, int16_t* voltage, uint32_t* samples)
{
	*samples = 0;
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS status = PICO_OK;
	if (!SCOPE_CURRENT_ONLY)
		status = ps2000aSetDataBuffer(VHandler, SAMPLING_ACTIVE_CHANNEL, voltage, CaptureSamples, 0, PS2000A_RATIO_MODE_NONE);
	if (status == PICO_OK)
		status = ps2000aSetDataBuffer(IHandler, SAMPLING_ACTIVE_CHANNEL, current, CaptureSamples, 0, PS2000A_RATIO_MODE_NONE);

	if (status == PICO_OK && !SCOPE_CURRENT_ONLY)
		status = SAMPLER_ReadChannel(VHandler);
	if (status == PICO_OK)
		status = SAMPLER_ReadChannel(IHandler);

	// Stop both devices even if one read failed. Preserve the first error.
	const PICO_STATUS stopStatus = SAMPLER_Stop();
	if (status != PICO_OK)
		return status;
	if (stopStatus != PICO_OK)
		return stopStatus;

	*samples = CaptureSamples;
	return PICO_OK;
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
