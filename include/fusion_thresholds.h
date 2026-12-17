#ifndef FUSION_THRESHOLDS_H
#define FUSION_THRESHOLDS_H

#include <math.h>

/*
 * Soglie di allerta dei sensori in fusion_sensors.h.
 * Compila i valori: THRESHOLD_NONE significa "nessuna soglia" (regola ignorata).
 */
#define THRESHOLD_NONE NAN

/* Un valore e anomalo se supera (ABOVE) o scende sotto (BELOW) la soglia. */
#define THRESHOLD_ABOVE 1
#define THRESHOLD_BELOW (-1)

typedef enum {
	CPU_LIMIT_UNKNOWN,
	CPU_LIMIT_NORMAL,
	CPU_LIMIT_LIGHT,
	CPU_LIMIT_MEDIUM,
	CPU_LIMIT_HIGH
} cpu_limit_state_t;

typedef struct {
	double enter;
	double exit;
} cpu_limit_band_t;

/* Soglie in gradi Celsius: ingresso in salita, rientro in discesa. */
typedef struct {
	const char *sensor_oid;
	cpu_limit_band_t light;
	cpu_limit_band_t medium;
	cpu_limit_band_t high;
} cpu_limit_thresholds_t;

/**/

/* Sensore predefinito per lo stato CPU e la limitazione; modificabile con --cpu-sensor. */
#define CPU_LIMIT_TEMPERATURE_SENSOR_OID "HUAWEI-ECC-MIB::hwTempHumTempSensor.4123"

#define CPU_LIMIT_TEMPERATURE_THRESHOLDS_INITIALIZER { \
	CPU_LIMIT_TEMPERATURE_SENSOR_OID, \
	{37.9, 37.0}, \
	{38.9, 38.0}, \
	{39.9, 39.0} \
}

/*
 * Soglie numeriche.
 * X(oid, direzione, attenzione, critico, isteresi)
 * - attenzione e critico: valori nell'unita del sensore (dopo la divisione per
 *   la scala del MIB, quindi gli stessi del CSV).
 * - isteresi: di quanto il valore deve rientrare rispetto alla soglia prima di
 *   tornare allo stato precedente, per evitare oscillazioni.
 */
#define FUSION_NUMERIC_THRESHOLDS(X) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageSupplyAirTemperature.4121", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageSupplyAirTemperature.4122", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageReturnAirTemperature.4121", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageReturnAirTemperature.4122", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageColdAisleTemperature.4121", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageColdAisleTemperature.4122", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwTempHumTempSensor.4123", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwTempHumTempSensor.4124", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwTempHumHumSensor.4123", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwTempHumHumSensor.4124", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInnerTemperature.4118", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInnerTemperature.4119", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GALoadRatio.4118", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GALoadRatio.4119", THRESHOLD_ABOVE, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInputVoltage.4118", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInputVoltage.4119", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABypassVoltage.4118", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABypassVoltage.4119", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputVoltage.4118", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputVoltage.4119", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryRemainRatio.4118", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryRemainRatio.4119", THRESHOLD_BELOW, THRESHOLD_NONE, THRESHOLD_NONE, THRESHOLD_NONE)

/*
 * Sensori a stati (unita "state").
 * X(oid, codice_normale, gravita_se_diverso)
 * - codice_normale: codice MIB atteso in funzionamento regolare, oppure
 *   THRESHOLD_NONE se non lo conosci (regola ignorata).
 * - gravita_se_diverso: THRESHOLD_STATE_WARNING o THRESHOLD_STATE_CRITICAL.
 * Codici MIB: UPS comunicazione 1=normale; modo alimentazione 3=rete;
 * avvio 4=completato; parallelo 2=parallelo; batterie 4=carica di mantenimento.
 * I contatti digitali (fumo, perdite d'acqua, uscita ECC, relè DO1/DO2) hanno
 * 1=open e 2=closed: il codice normale dipende dal cablaggio, da verificare.
 */
#define THRESHOLD_STATE_WARNING 1
#define THRESHOLD_STATE_CRITICAL 2

#define FUSION_STATE_THRESHOLDS(X) \
	X("HUAWEI-ECC-MIB::hwECCSysAIDI1DIstatus.0", THRESHOLD_NONE, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwECCSysAIDI3DIstatus.0", THRESHOLD_NONE, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwECCSysDOStatus.0", THRESHOLD_NONE, THRESHOLD_STATE_WARNING) \
	X("HUAWEI-ECC-MIB::hwMonitorDO1AlarmConduct.0", THRESHOLD_NONE, THRESHOLD_STATE_WARNING) \
	X("HUAWEI-ECC-MIB::hwMonitorDO2AlarmConduct.0", THRESHOLD_NONE, THRESHOLD_STATE_WARNING) \
	X("HUAWEI-ECC-MIB::hwUPS2000GACommStatus.4118", 1, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwUPS2000GACommStatus.4119", 1, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAPowerMode.4118", 3, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAPowerMode.4119", 3, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAStartupStatus.4118", 4, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAStartupStatus.4119", 4, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAParallelStatus.4118", 2, THRESHOLD_STATE_WARNING) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAParallelStatus.4119", 2, THRESHOLD_STATE_WARNING) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryStatus.4118", 4, THRESHOLD_STATE_CRITICAL) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryStatus.4119", 4, THRESHOLD_STATE_CRITICAL)



#endif
