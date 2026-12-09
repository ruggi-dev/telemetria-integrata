#ifndef FUSION_SENSORS_H
#define FUSION_SENSORS_H

/*
 * name, output unit, MIB scale divisor, expected ASN.1 type.
 * Unit "state" marks an enumerated value: the CSV stores the numeric MIB code.
 */
#define FUSION_SENSORS(X) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageSupplyAirTemperature.4121", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageSupplyAirTemperature.4122", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageReturnAirTemperature.4121", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageReturnAirTemperature.4122", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageColdAisleTemperature.4121", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010AverageColdAisleTemperature.4122", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010PsuInputPower.4121", "W", 1, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwNetCol5000A010PsuInputPower.4122", "W", 1, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwTempHumTempSensor.4123", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwTempHumTempSensor.4124", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwTempHumHumSensor.4123", "%", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwTempHumHumSensor.4124", "%", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwTempHumHumLower.4123", "%", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwTempHumHumLower.4124", "%", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputActivePower.4118", "kW", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputActivePower.4119", "kW", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GALoadRatio.4118", "%", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GALoadRatio.4119", "%", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwPowerModuleDcOutputPower.111", "raw/10", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwECCSysAIDI1DIstatus.0", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwECCSysAIDI3DIstatus.0", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwECCSysDOStatus.0", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwMonitorDO1AlarmConduct.0", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwMonitorDO2AlarmConduct.0", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GACommStatus.4118", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GACommStatus.4119", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAPowerMode.4118", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAPowerMode.4119", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAStartupStatus.4118", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAStartupStatus.4119", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAParallelStatus.4118", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAParallelStatus.4119", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInnerTemperature.4118", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInnerTemperature.4119", "C", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInputVoltage.4118", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInputVoltage.4119", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInputFrequency.4118", "Hz", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAInputFrequency.4119", "Hz", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABypassVoltage.4118", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABypassVoltage.4119", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputVoltage.4118", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputVoltage.4119", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryStatus.4118", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryStatus.4119", "state", 1, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryRemainRatio.4118", "%", 1, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryRemainRatio.4119", "%", 1, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryVoltage.4118", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryVoltage.4119", "V", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryCurrent.4118", "A", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GABatteryCurrent.4119", "A", 10, ASN_INTEGER)

#define FUSION_SENSOR_COUNT_ENTRY(name, unit, divisor, type) + 1
enum { FUSION_SENSOR_COUNT = 0 FUSION_SENSORS(FUSION_SENSOR_COUNT_ENTRY) };
#undef FUSION_SENSOR_COUNT_ENTRY

#endif
