#ifndef FUSION_SENSORS_H
#define FUSION_SENSORS_H

/* name, output unit, MIB scale divisor, expected ASN.1 type */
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
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputActivePower.4118", "kW", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GAOutputActivePower.4119", "kW", 10, ASN_INTEGER) \
	X("HUAWEI-ECC-MIB::hwUPS2000GALoadRatio.4118", "%", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwUPS2000GALoadRatio.4119", "%", 10, ASN_GAUGE) \
	X("HUAWEI-ECC-MIB::hwPowerModuleDcOutputPower.111", "raw/10", 10, ASN_INTEGER)

#define FUSION_SENSOR_COUNT_ENTRY(name, unit, divisor, type) + 1
enum { FUSION_SENSOR_COUNT = 0 FUSION_SENSORS(FUSION_SENSOR_COUNT_ENTRY) };
#undef FUSION_SENSOR_COUNT_ENTRY

#endif
