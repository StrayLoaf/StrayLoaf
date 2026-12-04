#pragma once

#include "ppd-driver-cpu.h"

#define PPD_TYPE_DRIVER_QCOM (ppd_driver_qcom_get_type ())
G_DECLARE_FINAL_TYPE (PpdDriverQcom, ppd_driver_qcom, PPD, DRIVER_QCOM, PpdDriverCpu)
