#ifndef __SAMPLER_H__
#define __SAMPLER_H__

// Includes
//
#include <stdint.h>
#include "External\PicoStatus.h"
#include "External\ps2000aApi.h"

struct SamplerAdcLimits
{
	int16_t minimum;
	int16_t maximum;

	float Normalize(int16_t sample) const
	{
		return sample < 0 ? (float)sample / -(int)minimum : (float)sample / maximum;
	}
};

const SamplerAdcLimits& SAMPLER_GetCurrentLimits();
const SamplerAdcLimits& SAMPLER_GetVoltageLimits();

// Functions
//
PICO_STATUS SAMPLER_Open(const char* ScopeSerialVoltage, const char* ScopeSerialCurrent, PICO_STATUS* VOpenStatus, PICO_STATUS* IOpenStatus);
void SAMPLER_GetHandlers(int16_t* Voltage, int16_t* Current);
PICO_STATUS SAMPLER_Init();
PICO_STATUS SAMPLER_Close();
PICO_STATUS SAMPLER_ConfigureChannels(PS2000A_RANGE VRange, PS2000A_RANGE IRange);
PS2000A_RANGE SAMPLER_SelectRange(float Voltage);
PS2000A_RANGE SAMPLER_GetSavedVRange();
PS2000A_RANGE SAMPLER_GetSavedIRange();
float SAMPLER_GetVRangeCoeff();
float SAMPLER_GetIRangeCoeff();
PICO_STATUS SAMPLER_ActivateSampling();
uint32_t SAMPLER_GetCaptureSamples();
bool SAMPLING_Finished(PICO_STATUS* status);
PICO_STATUS SAMPLER_ConnectOutputBuffers(short *BufferI, unsigned int BufferILength, short *BufferV, unsigned int BufferVLength);
PICO_STATUS SAMPLER_GetValues(unsigned int *noOfSamples);
PICO_STATUS SAMPLER_Stop();

#endif	// __SAMPLER_H__
