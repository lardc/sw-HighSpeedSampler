// Headers
//
#include "stdafx.h"
#include "Logic.h"

// Includes
//
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <Windows.h>
#include "Controller\Global.h"
#include "Controller\Math\Calculate.h"
#include "Controller\Math\FIR.h"
#include "Controller\Math\SplineFilter.h"
#include "Platform\DataTable.h"
#include "Platform\DeviceObjectDictionary.h"
#include "Info.h"

// Variables
//
static int16_t MEMBUF_ScopeI[SAMPLING_SAMPLES], MEMBUF_ScopeV[SAMPLING_SAMPLES];
static float MEMBUF_fScopeI[SAMPLING_SAMPLES], MEMBUF_fScopeV[SAMPLING_SAMPLES];
static float MEMBUF_fScopeIFiltered[SAMPLING_SAMPLES], MEMBUF_fScopeVFiltered[SAMPLING_SAMPLES];
static uint32_t MEMBUF_Scope_Counter, SCOPE_ReadFullCounter;
static float ShuntResCache, VoltageKCache;

// CRC-32/ISO-HDLC over the exact serial bytes (case and slash included).
static uint32_t LOGIC_SerialCRC32(const char* serial)
{
	uint32_t crc = UINT32_MAX;
	while (*serial)
	{
		crc ^= (uint8_t)*serial++;
		for (int bit = 0; bit < 8; ++bit)
			crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u);
	}
	return ~crc;
}

struct CalibrationBinding
{
	uint32_t actual;
	uint32_t previous;

	void Check(const char* role, uint16_t low, uint16_t high, bool initial)
	{
		const uint32_t saved = DataTable[low] | ((uint32_t)DataTable[high] << 16);
		if (!initial && saved == previous)
			return;
		previous = saved;

		char message[256];
		sprintf_s(message, sizeof(message),
			"%s scope calibration %s: saved CRC32 %08X, actual %08X (reg %u=%u, reg %u=%u)",
			role, !saved ? "not set" : saved == actual ? "matched" : "mismatch",
			saved, actual, (unsigned)low, actual & 0xFFFFu, (unsigned)high, actual >> 16);
		InfoPrint(saved && saved == actual ? IP_Info : IP_Warn, message);
	}
};

static CalibrationBinding CurrentBinding, VoltageBinding;

static void LOGIC_CheckCalibrationBindings(bool initial)
{
	CurrentBinding.Check("Current", REG_I_SERIAL_CRC_L, REG_I_SERIAL_CRC_H, initial);
	if (!SCOPE_CURRENT_ONLY)
		VoltageBinding.Check("Voltage", REG_U_SERIAL_CRC_L, REG_U_SERIAL_CRC_H, initial);
}

// Keep SCCI register addresses independent of the driver's range numbering.
static uint16_t LOGIC_CurrentCalibration(PS2000A_RANGE range)
{
	switch (range)
	{
		case PS2000A_100MV: return REG_I_3_P2;
		case PS2000A_200MV: return REG_I_4_P2;
		case PS2000A_500MV: return REG_I_5_P2;
		case PS2000A_1V:    return REG_I_6_P2;
		case PS2000A_2V:    return REG_I_7_P2;
		case PS2000A_5V:    return REG_I_8_P2;
		default:            return 0;
	}
}

static uint16_t LOGIC_VoltageCalibration(PS2000A_RANGE range)
{
	switch (range)
	{
		case PS2000A_500MV: return REG_U_5_P2;
		case PS2000A_1V:    return REG_U_6_P2;
		case PS2000A_2V:    return REG_U_7_P2;
		case PS2000A_5V:    return REG_U_8_P2;
		case PS2000A_10V:   return REG_U_9_P2;
		default:            return 0;
	}
}

// Functions
//
PICO_STATUS LOGIC_PicoScopeInit(const char *ScopeSerialVoltage, const char *ScopeSerialCurrent)
{
	char message[256];
	PICO_STATUS status, VOpenStatus = PICO_OK, IOpenStatus = PICO_OK;

	LOGIC_PicoScopeList();

	InfoPrint(IP_Info, "Attempt to open scopes");
	status = SAMPLER_Open(ScopeSerialVoltage, ScopeSerialCurrent, &VOpenStatus, &IOpenStatus);

	if (!SCOPE_CURRENT_ONLY)
	{
		sprintf_s(message, 256, "Voltage scope %.128s, open status: 0x%08x", ScopeSerialVoltage, VOpenStatus);
		InfoPrint(VOpenStatus == PICO_OK ? IP_Info : IP_Warn, message);
	}
	if (SCOPE_CURRENT_ONLY || VOpenStatus == PICO_OK)
	{
		sprintf_s(message, 256, "Current scope %.128s, open status: 0x%08x", ScopeSerialCurrent, IOpenStatus);
		InfoPrint(IOpenStatus == PICO_OK ? IP_Info : IP_Warn, message);
	}

	if (status == PICO_OK)
	{
		InfoPrint(IP_Info, "Scopes are opened");
		CurrentBinding.actual = LOGIC_SerialCRC32(ScopeSerialCurrent);
		if (!SCOPE_CURRENT_ONLY)
			VoltageBinding.actual = LOGIC_SerialCRC32(ScopeSerialVoltage);
		LOGIC_CheckCalibrationBindings(true);
		status = SAMPLER_Init();
		if (status != PICO_OK)
			SAMPLER_Close();
	}

	int16_t VHandler, IHandler;
	SAMPLER_GetHandlers(&VHandler, &IHandler);
	sprintf_s(message, 256, "Voltage handle: %d, current handle: %d", VHandler, IHandler);
	InfoPrint(status == PICO_OK ? IP_Info : IP_Warn, message);

	return status;
}
//----------------------------------------------

int16_t LOGIC_PicoScopeList()
{
	char Serials[256] = {}, message[320];
	int16_t Count = 0, StringLength = 256;

	if (ps2000aEnumerateUnits(&Count, (int8_t *)Serials, &StringLength) != PICO_OK)
	{
		InfoPrint(IP_Warn, "Cannot enumerate PicoScope units");
		return 0;
	}

	sprintf_s(message, 256, "Detected scopes count: %d", Count);
	InfoPrint(IP_Info, message);

	sprintf_s(message, sizeof(message), "Detected scopes serials: %.255s", Serials);
	InfoPrint(IP_Info, message);

	return Count;
}
//----------------------------------------------

PICO_STATUS LOGIC_PicoScopeActivate()
{
	PICO_STATUS status;
	PS2000A_RANGE iv_range, v_range;
	float CurrentSet, CurrentSetV, VoltageSet;
	char message[256];

	LOGIC_CheckCalibrationBindings(false);

	// Current parameters
	ShuntResCache = (float)DataTable[REG_SHUNT_RES_N] / DataTable[REG_SHUNT_RES_D];
	CurrentSet = (float)DataTable[REG_CURRENT_AMPL];
	CurrentSetV = 0.001f * CurrentSet * ShuntResCache;
	
	// Voltage parameters
	VoltageKCache = SCOPE_CURRENT_ONLY ? 1.0f : (float)DataTable[REG_VOLTAGE_K_N] / DataTable[REG_VOLTAGE_K_D];
	float Vmax = fabsf(SAMPLING_QRR_VR) * 2;
	if (DataTable[REG_MEASURE_MODE] == MODE_QRR_TQ && DataTable[REG_VOLTAGE_AMPL] > Vmax)
		Vmax = DataTable[REG_VOLTAGE_AMPL];
	VoltageSet = Vmax / VoltageKCache;
	if ((status = SAMPLER_ConfigureChannels(v_range  = SAMPLER_SelectRange(VoltageSet),
											iv_range = SAMPLER_SelectRange(CurrentSetV))) == PICO_OK)
	{
		status = SAMPLER_ActivateSampling();
	}

	// Diagnostic output
	sprintf_s(message, 256, "Shunt, mOhm: %.3f; Range: %d; Max I voltage, V: %.3f", ShuntResCache, iv_range, CurrentSetV);
	InfoPrint(IP_Info, message);
	sprintf_s(message, 256, "Voltage range: %d; Max voltage, V: %.3f; Max div voltage, V: %.3f", v_range, Vmax, VoltageSet);
	InfoPrint(IP_Info, message);

	return status;
}
// ----------------------------------------

PICO_STATUS LOGIC_HandleSamplerData(uint16_t* CalcProblem, uint32_t* Index0, float* Irr, float* trr, float* Qrr,
	float* dIdt, float* Id, float* Vd, bool UseVoltage, bool UseTrr050Method, uint32_t* Index0V, float* Time09,
	float* trs, float* trf, float* Vr_min, uint16_t SetVd, bool* DutTrig, uint32_t* IndexIrr)
{
	char message[256];

	PICO_STATUS status;
	bool InvertCurrent = (DataTable[REG_INVERT_CURRENT] == 1);
	float Actual_dIdt = 0;

	SCOPE_ReadFullCounter = 0;
	*CalcProblem = PROBLEM_NONE;

	uint32_t NSamples = SAMPLER_GetCaptureSamples();

	// Get scope data
	if ((status = SAMPLER_ConnectOutputBuffers(MEMBUF_ScopeI, NSamples, MEMBUF_ScopeV, NSamples)) == PICO_OK)
	{
		MEMBUF_Scope_Counter = NSamples;

		sprintf_s(message, 256, "Number of samples: %d; sampling time: %.3f", NSamples, NSamples * SAMPLING_TIME_FRACTION);
		InfoPrint(IP_Info, message);

		status = SAMPLER_GetValues(&MEMBUF_Scope_Counter);
		PICO_STATUS stopStatus = SAMPLER_Stop();
		if (status == PICO_OK)
		{
			if ((status = stopStatus) == PICO_OK)
			{
				// Convert to current
				float P2_I = 0.0f, P1_I = 1.0f, P0_I = 0.0f;
				PS2000A_RANGE IRange = SAMPLER_GetSavedIRange();
				const uint16_t CurrentOffset = LOGIC_CurrentCalibration(IRange);
				if (CurrentOffset)
				{
					P2_I = (float)(int16_t)DataTable[CurrentOffset] / 1e6f;
					P1_I = (float)DataTable[CurrentOffset + 1] / 1e3f;
					P0_I = (float)(int16_t)DataTable[CurrentOffset + 2];
				}

				// Diagnostic output
				sprintf_s(message, 256, "Shunt, mOhm: %.3f; Range: %d; Range-K: %.2f; P2: %.6f; P1: %.3f; P0: %.1f",
					ShuntResCache, IRange, SAMPLER_GetIRangeCoeff(), P2_I, P1_I, P0_I);
				InfoPrint(IP_Info, message);

				const SamplerAdcLimits& currentLimits = SAMPLER_GetCurrentLimits();
				const float currentScale = SAMPLER_GetIRangeCoeff() / (ShuntResCache * 0.001f);
				for (uint32_t i = 0; i < MEMBUF_Scope_Counter; ++i)
				{
					const int16_t raw = MEMBUF_ScopeI[i];
					float ScopeI = currentLimits.Normalize(raw) * currentScale;
					if (InvertCurrent)
					{
						ScopeI = -ScopeI;
						// Preserve the polarity of the raw trace exported over SCCI.
						MEMBUF_ScopeI[i] = raw == INT16_MIN ? INT16_MAX : -raw;
					}
					MEMBUF_fScopeI[i] = ScopeI * ScopeI * P2_I + ScopeI * P1_I + P0_I;
				}

				FIR_Apply(MEMBUF_fScopeI, MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter);
				SPLINE_Apply(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter);

				float P2_U = 0.0f, P1_U = 1.0f, P0_U = 0.0f;
				PS2000A_RANGE VRange = SAMPLER_GetSavedVRange();
				const uint16_t VoltageOffset = LOGIC_VoltageCalibration(VRange);
				if (VoltageOffset)
				{
					P2_U = (float)(int16_t)DataTable[VoltageOffset] / 1e6f;
					P1_U = (float)DataTable[VoltageOffset + 1] / 1e3f;
					P0_U = (float)(int16_t)DataTable[VoltageOffset + 2];
				}

				// Diagnostic output
				sprintf_s(message, 256, "Voltage range: %d; Range-K: %.2f; P2: %.6f; P1: %.3f; P0: %.1f",
					VRange, SAMPLER_GetVRangeCoeff(), P2_U, P1_U, P0_U);
				InfoPrint(IP_Info, message);

				if (!SCOPE_CURRENT_ONLY)
				{
					// Convert to voltage
					const SamplerAdcLimits& voltageLimits = SAMPLER_GetVoltageLimits();
					const float voltageScale = SAMPLER_GetVRangeCoeff() * VoltageKCache;

					for (uint32_t i = 0; i < MEMBUF_Scope_Counter; ++i)
					{
						float ScopeU = voltageLimits.Normalize(MEMBUF_ScopeV[i]) * voltageScale;
						MEMBUF_fScopeV[i] = ScopeU * ScopeU * P2_U + ScopeU * P1_U + P0_U;
					}

					FIR_Apply(MEMBUF_fScopeV, MEMBUF_fScopeVFiltered, MEMBUF_Scope_Counter);
					SPLINE_Apply(MEMBUF_fScopeVFiltered, MEMBUF_Scope_Counter);
				}

				// Main calculations
				try
				{
					sprintf_s(message, 256, "Results:");
					InfoPrint(IP_Info, message);

					// Calculate Index0 and Irr parameters
					uint32_t Index_0 = 0, Index_Irr = 0;
					if (!CALC_IrrAndZeroCrossingIndex(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter, &Index_0, &Index_Irr))
					{
						// No zero crossing: only Id and dIdt 
						sprintf_s(message, 256, "No current zero-crossing; Id and dIdt only");
						InfoPrint(IP_Warn, message);

						*Id = CALC_Id(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter);
						sprintf_s(message, 256, "Idc: %.1f", *Id);
						InfoPrint(IP_Info, message);

						if (*Id < (0.5f * (float)DataTable[REG_CURRENT_AMPL]))
							throw PROBLEM_MEASURED_ID_TOO_LOW;

						if (!CALC_dIdt(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter, MEMBUF_Scope_Counter,
							SAMPLING_TIME_FRACTION, &Actual_dIdt))
							throw PROBLEM_CALC_DIDT;

						if (dIdt) *dIdt = Actual_dIdt;
						sprintf_s(message, 256, "Actual dIdt : %.2f", Actual_dIdt);
						InfoPrint(IP_Info, message);

						throw PROBLEM_CALC_IRR;
					}

					if (Index0) *Index0 = Index_0;
					if (IndexIrr) *IndexIrr = Index_Irr;
					float _Irr = fabsf(MEMBUF_fScopeIFiltered[Index_Irr]);
					if (Irr) *Irr = _Irr;

					sprintf_s(message, 256, "Index 0: %d; Index Irr: %d, Irr: %.1f", Index_0, Index_Irr, _Irr);
					InfoPrint(IP_Info, message);

					// Calculate Irr pivot points
					uint32_t Index_025 = 0;
					if (!CALC_IrrFractionIndex(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter, Index_Irr,
						UseTrr050Method ? 0.5f : 0.25f, &Index_025))
						throw PROBLEM_CALC_IRR_025;

					sprintf_s(message, 256, "Index Irr_low (0.25): %d", Index_025);
					InfoPrint(IP_Info, message);

					uint32_t Index_09 = 0;
					if (!CALC_IrrFractionIndex(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter, Index_Irr, 0.9f, &Index_09))
						throw PROBLEM_CALC_IRR_090;

					sprintf_s(message, 256, "Index Irr_high (0.9): %d", Index_09);
					InfoPrint(IP_Info, message);

					// Calculate trr and fixing sampling time
					uint32_t Index_trr = CALC_trrIndex(MEMBUF_fScopeIFiltered[Index_025], MEMBUF_fScopeIFiltered[Index_09],
						Index_025, Index_09);

					uint32_t trr_ticks = (Index_trr > Index_0) ? Index_trr - Index_0 : 0;
					if (trr_ticks == 0)
						throw PROBLEM_CALC_TRR;

					float trr_P2 = (float)(int16_t)DataTable[REG_TRR_P2] / 1e6f;
					float trr_P1 = (float)DataTable[REG_TRR_P1] / 1e3f;
					float trr_P0 = (float)(int16_t)DataTable[REG_TRR_P0];
					sprintf_s(message, 256, "trr fine tune P2: %e, P1: %e, P0: %e", trr_P2, trr_P1, trr_P0);
					InfoPrint(IP_Info, message);

					float trr_raw = SAMPLING_TIME_FRACTION * trr_ticks;
					float trr_tuned = trr_raw * trr_raw * trr_P2 + trr_raw * trr_P1 + trr_P0;
					if (trr_tuned <= 0.0f)
						throw PROBLEM_CALC_TRR;

					if (trr) *trr = trr_tuned;

					float TunedSamplingTimeFraction = trr_tuned / trr_ticks;

					sprintf_s(message, 256, "Index trr: %d, trr ticks: %d, trr_raw: %.3f, trr_tuned: %.3f, tuned time fraction: %.6f",
						Index_trr, trr_ticks, trr_raw, trr_tuned, TunedSamplingTimeFraction);
					InfoPrint(IP_Info, message);

					// Calculate time from zero crossing to 0.9 irr from rising side
					if (Time09)
					{
						*Time09 = TunedSamplingTimeFraction * (Index_09 - Index_0);
						sprintf_s(message, 256, "Time 0.90: %.3f", *Time09);
						InfoPrint(IP_Info, message);
					}

					// Calculate trs, trf
					float _trs = TunedSamplingTimeFraction * (Index_Irr - Index_0);
					float _trf = trr_tuned - _trs;
					sprintf_s(message, 256, "trs: %.3f, trf: %.3f", _trs, _trf);
					InfoPrint(IP_Info, message);
					if (trs) *trs = _trs;
					if (trf) *trf = _trf;
				
					// Calculate Qrr
					float _Qrr = CALC_Qrr(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter, Index_0, Index_trr, TunedSamplingTimeFraction);
					if (_Qrr <= 0.0f)
						throw PROBLEM_CALC_QRR;
					sprintf_s(message, 256, "Qrr: %.2f", _Qrr);
					InfoPrint(IP_Info, message);
					if (Qrr) *Qrr = _Qrr;

					// Calculate actual dIdt (unfixed sampling time is used)
					if (!CALC_dIdt(MEMBUF_fScopeIFiltered, Index_0, Index_Irr, SAMPLING_TIME_FRACTION, &Actual_dIdt))
						throw PROBLEM_CALC_DIDT;

					if (dIdt) *dIdt = Actual_dIdt;

					sprintf_s(message, 256, "Actual dIdt: %.2f", Actual_dIdt);
					InfoPrint(IP_Info, message);

					// Calculate Id
					*Id = CALC_Id(MEMBUF_fScopeIFiltered, Index_0);

					sprintf_s(message, 256, "Idc: %.1f", *Id);
					InfoPrint(IP_Info, message);

					if (*Id < (0.5f * (float)DataTable[REG_CURRENT_AMPL]))
						throw PROBLEM_MEASURED_ID_TOO_LOW;

					// Calculate voltage parameters
					if (!SCOPE_CURRENT_ONLY)
					{
						float _Vr_min = 0.0f;
						CALC_Vr_min(MEMBUF_fScopeVFiltered, Index_0, Index_trr, &_Vr_min);
						if (Vr_min) *Vr_min = _Vr_min;

						sprintf_s(message, 256, "Vr_min: %.1f", _Vr_min);
						InfoPrint(IP_Info, message);

						if(UseVoltage)
						{
							uint32_t Index_0V = 0, Index_Vd = 0;
							bool ZeroCrossingCalcOK = CALC_OSVZeroCrossing(MEMBUF_fScopeVFiltered, MEMBUF_Scope_Counter, &Index_0V, Vd, &Index_Vd);
							if (Index0V) *Index0V = Index_0V;

							sprintf_s(message, 256, "Set Vd: %u, detected Vd: %.1f, Index_0V: %d, Index_Vd: %d",
								SetVd, *Vd, Index_0V, Index_Vd);
							InfoPrint(IP_Info, message);

							// Extra logic for DUT trig check
							if (ZeroCrossingCalcOK)
							{
								bool DUTTrigResult;
								if (CALC_DUTTrig(MEMBUF_fScopeVFiltered, MEMBUF_Scope_Counter, Index_0V, SetVd,
									DataTable[REG_FLATTOP_DUT_US], (float)DataTable[REG_FLATTOP_DUT_HYST] / 1000.0f, &DUTTrigResult))
								{
									if (DutTrig) *DutTrig = DUTTrigResult;
									sprintf_s(message, 256, "Extra logic for DUT trig detection: %s",
										DUTTrigResult ? "DUT trigged" : "DUT not trigged");
									InfoPrint(IP_Info, message);
								}
								else
									throw PROBLEM_CALC_VD_TRIG;
							}
							else
							{
								sprintf_s(message, 256, "DUT trigged based of zero-voltage calc fail");
								InfoPrint(IP_Info, message);
								if (DutTrig) *DutTrig = true;
							}
						}
					}
				}
				catch(int problem)
				{
					*CalcProblem = problem;
					sprintf_s(message, 256, "Exception. Problem: %d", problem);
					InfoPrint(IP_Warn, message);
				}
			}
		}
	}
	else
		SAMPLER_Stop();

	return status;
}
// ----------------------------------------

uint16_t LOGIC_GetXData(float* SrcBuffer, uint16_t* Buffer, uint16_t BufferSize,
	uint32_t Index0, uint32_t MulFactor, uint32_t ForceSectorRead, uint16_t* SampleTimeSteps, float OutMulFactor,
	bool ModeQrr, uint32_t IndexIrr)
{
	if (MEMBUF_Scope_Counter == 0 || BufferSize == 0)
		return 0;

	uint32_t startIndex = 0, endIndex = MEMBUF_Scope_Counter - 1;

	if (ForceSectorRead > 0)
	{
		// Diagnostic override: take a forced-length sector from the start of the capture
		endIndex = (ForceSectorRead < endIndex) ? ForceSectorRead : endIndex;
	}
	else if (ModeQrr && Index0 > 0 && IndexIrr > 0 && DataTable[REG_CURRENT_THRESHOLD] > 0)
	{
		// QRR only: window from zero-crossing until |I| recovers to the threshold % of Irr
		float CurrentThreshold = MEMBUF_fScopeIFiltered[IndexIrr] * DataTable[REG_CURRENT_THRESHOLD] / 100.0f;
		
		uint32_t NewEndIndex = IndexIrr;
		for (; NewEndIndex < MEMBUF_Scope_Counter; NewEndIndex++)
		{
			if (MEMBUF_fScopeIFiltered[NewEndIndex] > CurrentThreshold)
				break;
		}

		startIndex = Index0;
		endIndex = (MEMBUF_Scope_Counter == NewEndIndex) ? (MEMBUF_Scope_Counter - 1) : NewEndIndex;
	}
	else
	{
		// Default trim: MulFactor * Index0, or the full buffer
		endIndex = ((MulFactor * Index0) < endIndex && Index0 > 0) ? (MulFactor * Index0) : endIndex;
	}

	// Fit the window into the endpoint; one EP step equals dsRatio scope samples
	uint32_t SelectedPointsCounter = endIndex - startIndex + 1, dsRatio = 1;
	if (SelectedPointsCounter > BufferSize)
		dsRatio = SelectedPointsCounter / BufferSize + 1;

	uint32_t srcIndex = startIndex;
	uint16_t outIndex = 0;
	for (; (outIndex < BufferSize) && (srcIndex <= endIndex) && (srcIndex < MEMBUF_Scope_Counter); srcIndex += dsRatio, outIndex++)
		Buffer[outIndex] = (uint16_t)((int16_t)(SrcBuffer[srcIndex] * OutMulFactor));

	if (SampleTimeSteps)
		*SampleTimeSteps = dsRatio;

	return outIndex;
}
// ----------------------------------------

uint16_t LOGIC_GetIData(uint16_t* Buffer, uint16_t BufferSize,
	bool ModeQrr, uint32_t Index0, uint32_t Index0V, uint32_t ForceSectorRead, uint16_t* SampleTimeSteps,
	uint32_t IndexIrr)
{
	return LOGIC_GetXData(MEMBUF_fScopeIFiltered, Buffer, BufferSize,
		ModeQrr ? Index0 : Index0V, ModeQrr ? MUL_FACTOR_I : MUL_FACTOR_V,
		ForceSectorRead, SampleTimeSteps, EP_CURRENT_MUL, ModeQrr, IndexIrr);
}
// ----------------------------------------

uint16_t LOGIC_GetVData(uint16_t* Buffer, uint16_t BufferSize,
	bool ModeQrr, uint32_t Index0, uint32_t Index0V, uint32_t ForceSectorRead, uint16_t* SampleTimeSteps)
{
	return LOGIC_GetXData(MEMBUF_fScopeVFiltered, Buffer, BufferSize,
		ModeQrr ? Index0 : Index0V, ModeQrr ? MUL_FACTOR_I : MUL_FACTOR_V,
		ForceSectorRead, SampleTimeSteps, EP_VOLTAGE_MUL, ModeQrr, 0);
}
// ----------------------------------------

uint16_t LOGIC_xLoadFragment(uint16_t* BufferI, uint16_t* BufferV, uint16_t Size, uint16_t Scale, bool UseFiltered)
{
	uint16_t counter = 0;

	while (counter < Size && SCOPE_ReadFullCounter < MEMBUF_Scope_Counter)
	{
		if (UseFiltered)
		{
			BufferI[counter] = (uint16_t)((int16_t)MEMBUF_fScopeIFiltered[SCOPE_ReadFullCounter]);
			BufferV[counter] = (uint16_t)((int16_t)MEMBUF_fScopeVFiltered[SCOPE_ReadFullCounter]);
		}
		else
		{
			BufferI[counter] = (uint16_t)(MEMBUF_ScopeI[SCOPE_ReadFullCounter]);
			BufferV[counter] = (uint16_t)(MEMBUF_ScopeV[SCOPE_ReadFullCounter]);
		}

		++counter;
		SCOPE_ReadFullCounter += Scale;
	}

	return counter;
}
// ----------------------------------------

uint16_t LOGIC_LoadFragment(uint16_t* BufferI, uint16_t* BufferV, uint16_t Size, uint16_t Scale)
{
	return LOGIC_xLoadFragment(BufferI, BufferV, Size, Scale, true);
}
// ----------------------------------------

uint16_t LOGIC_LoadRawFragment(uint16_t* BufferI, uint16_t* BufferV, uint16_t Size, uint16_t Scale)
{
	return LOGIC_xLoadFragment(BufferI, BufferV, Size, Scale, false);
}
// ----------------------------------------

void LOGIC_xBufferToFile(void* Buffer, uint32_t BufferSize, const char* FileName, bool UseFloat)
{
	FILE *fPointer;
	char message[256];

	if (fopen_s(&fPointer, FileName, "w") == 0)
	{
		sprintf_s(message, "File %s opened", FileName);
		InfoPrint(IP_Info, message);

		for (uint32_t i = 0; i < BufferSize; i++)
		{
			if (UseFloat)
				fprintf(fPointer, "%.2f\n", ((float*)Buffer)[i]);
			else
				fprintf(fPointer, "%d\n", ((short*)Buffer)[i]);
		}

		fclose(fPointer);

		sprintf_s(message, "Write to %s completed", FileName);
		InfoPrint(IP_Info, message);
	}
	else
	{
		sprintf_s(message, "File %s not opened", FileName);
		InfoPrint(IP_Err, message);
	}
}
// ----------------------------------------

void LOGIC_FloatBufferToFile(float* Buffer, uint32_t BufferSize, const char* FileName)
{
	LOGIC_xBufferToFile((void*)Buffer, BufferSize, FileName, true);
}
// ----------------------------------------

void LOGIC_ShortBufferToFile(short* Buffer, uint32_t BufferSize, const char* FileName)
{
	LOGIC_xBufferToFile((void*)Buffer, BufferSize, FileName, false);
}
// ----------------------------------------

void LOGIC_CurrentToFile()
{
	LOGIC_ShortBufferToFile(MEMBUF_ScopeI, MEMBUF_Scope_Counter, "current_raw.csv");
	LOGIC_FloatBufferToFile(MEMBUF_fScopeIFiltered, MEMBUF_Scope_Counter, "current.csv");
}
// ----------------------------------------

void LOGIC_VoltageToFile()
{
	LOGIC_ShortBufferToFile(MEMBUF_ScopeV, MEMBUF_Scope_Counter, "voltage_raw.csv");
	LOGIC_FloatBufferToFile(MEMBUF_fScopeVFiltered, MEMBUF_Scope_Counter, "voltage.csv");
}
// ----------------------------------------

uint32_t LOGIC_GetSamplingSamples()
{
	float t_fall = (DataTable[REG_DC_FALL_TIME] > 0) ? (float)DataTable[REG_DC_FALL_TIME] : 0.0f;
	uint32_t samples = (uint32_t)((SAMPLING_T_CONST + t_fall) / SAMPLING_TIME_FRACTION);
	if (samples > (uint32_t)SAMPLING_SAMPLES)
		samples = (uint32_t)SAMPLING_SAMPLES;
	return samples;
}
// ----------------------------------------
