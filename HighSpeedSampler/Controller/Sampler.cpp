// Headers
//
#include "stdafx.h"
#include "Sampler.h"
#include "Info.h"

// Includes
//
#include "Global.h"
#include "Logic.h"
#include <math.h>
#include <string.h>

// Variables
//
static int16_t VHandler, IHandler;
static bool SamplingVDone = false, SamplingIDone = false;
static bool SamplingVLogged = false, SamplingILogged = false;
static PS2000A_RANGE SavedVRange = SAMPLING_DEFAULT_RANGE, SavedIRange = SAMPLING_DEFAULT_RANGE;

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

PICO_STATUS SAMPLER_ConfigureSamplingRate()
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	int32_t samples = LOGIC_GetSamplingSamples();
	PICO_STATUS status = SCOPE_CURRENT_ONLY ? PICO_OK : SAMPLER_CheckTimebase(VHandler, samples);
	return status == PICO_OK ? SAMPLER_CheckTimebase(IHandler, samples) : status;
}
//----------------------------------------------

PICO_STATUS SAMPLER_ConfigureTrigger()
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS ret_val = PICO_OK;
	if (SCOPE_CURRENT_ONLY || (ret_val = ps2000aSetSimpleTrigger(VHandler, 1, TRIGGER_SOURCE, TRIGGER_LEVEL, TRIGGER_MODE, 0, 0)) == PICO_OK)
		ret_val = ps2000aSetSimpleTrigger(IHandler, 1, TRIGGER_SOURCE, TRIGGER_LEVEL, TRIGGER_MODE, 0, 0);

	return ret_val;
}
//----------------------------------------------

PICO_STATUS SAMPLER_Init()
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS ret_val = PICO_OK;
	if ((ret_val = SAMPLER_ConfigureChannels(SAMPLING_DEFAULT_RANGE, SAMPLING_DEFAULT_RANGE)) == PICO_OK)
		if ((ret_val = SAMPLER_ConfigureSamplingRate()) == PICO_OK)
			return SAMPLER_ConfigureTrigger();
	
	return ret_val;
}
//----------------------------------------------

PS2000A_RANGE SAMPLER_SelectRange(float Voltage)
{
	float v = (float)fabsf(Voltage * SAMPLING_SAFE_RANGE_RATIO);

	if (v < 0.01f)
		return PS2000A_10MV;
	else if (v < 0.02f)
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

float SAMPLER_GetRangeCoeff(PS2000A_RANGE Range)
{
	switch (Range)
	{
		case PS2000A_10MV:
			return 0.01f;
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
		ret_val = ps2000aSetChannel(Handler, SAMPLING_OFF_CHANNEL, 0, PS2000A_DC, PS2000A_20V, 0);

	return ret_val;
}
//----------------------------------------------

PICO_STATUS SAMPLER_ConfigureChannels(PS2000A_RANGE VRange, PS2000A_RANGE IRange)
{
	PICO_STATUS ret_val = PICO_OK;

	SavedVRange = VRange;
	SavedIRange = IRange;

	if (SCOPE_CURRENT_ONLY || (ret_val = SAMPLER_ConfigureChannelsX(VHandler, VRange)) == PICO_OK)
		ret_val = SAMPLER_ConfigureChannelsX(IHandler, IRange);

	return ret_val;
}
//----------------------------------------------

void __stdcall SAMPLER_CallBack(int16_t Handler, PICO_STATUS status, void *pParameter)
{
	if (Handler == VHandler)
		SamplingVDone = true;
	else if (Handler == IHandler)
		SamplingIDone = true;
}
//----------------------------------------------

PICO_STATUS SAMPLER_ActivateSampling()
{
	if (DIAG_EMULATE_SCOPES)
	{
		SamplingVDone = SamplingIDone = true;
		SamplingVLogged = SamplingILogged = false;
		return PICO_OK;
	}

	PICO_STATUS ret_val = PICO_OK;
	SamplingVDone = SamplingIDone = false;
	SamplingVLogged = SamplingILogged = false;

	if (SCOPE_CURRENT_ONLY)
		SamplingVDone = true;

	// SetChannel at test start clears the trigger. Re-arm the external input
	// PS2000A_EXTERNAL after the final channel setup.
	ret_val = SAMPLER_ConfigureTrigger();
	if (ret_val != PICO_OK)
	{
		char message[256];
		sprintf_s(message, 256, "External trigger setup failed: 0x%08x", ret_val);
		InfoPrint(IP_Err, message);
		return ret_val;
	}

	uint32_t samples = LOGIC_GetSamplingSamples();
	if (SCOPE_CURRENT_ONLY ||
		(ret_val = ps2000aRunBlock(VHandler, 0, samples, SAMPLING_TIME_BASE, 1, NULL, 0, SAMPLER_CallBack, NULL)) == PICO_OK)
	{
		ret_val = ps2000aRunBlock(IHandler, 0, samples, SAMPLING_TIME_BASE, 1, NULL, 0, SAMPLER_CallBack, NULL);
		if (ret_val != PICO_OK && !SCOPE_CURRENT_ONLY)
			ps2000aStop(VHandler);
	}

	return ret_val;
}
//----------------------------------------------

bool SAMPLING_Finished()
{
	if (SamplingVDone)
	{
		if (!SamplingVLogged)
		{
			InfoPrint(IP_Info, "V Sampling Finish");
			SamplingVLogged = true;
		}
		if (SamplingIDone && !SamplingILogged)
		{
			InfoPrint(IP_Info, "I Sampling Finish");
			SamplingILogged = true;
		}
	}
	return (SamplingVDone && SamplingIDone);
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

	PICO_STATUS ret_val = PICO_OK;
	if (SCOPE_CURRENT_ONLY || (ret_val = ps2000aGetValues(VHandler, 0, noOfSamples, 0, PS2000A_RATIO_MODE_NONE, 0, NULL)) == PICO_OK)
		ret_val = ps2000aGetValues(IHandler, 0, noOfSamples, 0, PS2000A_RATIO_MODE_NONE, 0, NULL);

	return ret_val;
}
//----------------------------------------------

PICO_STATUS SAMPLER_Stop()
{
	if (DIAG_EMULATE_SCOPES)
		return PICO_OK;

	PICO_STATUS vStatus = SCOPE_CURRENT_ONLY ? PICO_OK : ps2000aStop(VHandler);
	PICO_STATUS iStatus = ps2000aStop(IHandler);
	return vStatus != PICO_OK ? vStatus : iStatus;
}
//----------------------------------------------
