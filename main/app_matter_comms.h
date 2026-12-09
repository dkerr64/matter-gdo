/****************************************************************************
 *
 * Copyright (c) 2023-26 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 */
#pragma once

// ESP-IDF include files...
#include <esp_err.h>

// ESP-Matter SDK include files...
#include <clusters/closure_control/integration.h>
#include <clusters/closure_dimension/integration.h>
#include <clusters/occupancy_sensing/integration.h>
#include <clusters/time_synchronization/integration.h>
#include <esp_matter.h>
#include <esp_matter_attribute.h>
#include <esp_matter_cluster.h>
#include <esp_matter_console.h>
#include <esp_matter_data_model.h>
#include <esp_matter_data_model_provider.h>
#include <esp_matter_ota.h>
#include <esp_matter_providers.h>

// Connected Home Alliance CHIP include files...
#include <app/clusters/basic-information/BasicInformationCluster.h>
#include <app/clusters/closure-control-server/ClosureControlCluster.h>
#include <app/clusters/closure-dimension-server/ClosureDimensionCluster.h>
#include <app/clusters/mode-select-server/supported-modes-manager.h>
#include <app/clusters/occupancy-sensor-server/OccupancySensingCluster.h>
#include <app/clusters/time-synchronization-server/DefaultTimeSyncDelegate.h>
#include <app/reporting/reporting.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/ESP32/ESP32FactoryDataProvider.h>



extern bool matter_comms_init_done;

extern uint16_t closure_endpoint_id;
extern uint16_t dimension_endpoint_id;
extern uint16_t light_endpoint_id;
extern uint16_t lock_endpoint_id;
extern uint16_t mode_select_endpoint_id;
extern uint16_t occupancy_endpoint_id;

extern char gdo_mode[65];

extern void matter_comms_init();
extern void matter_comms_shutdown();

extern esp_err_t matter_set_mode(uint8_t mode);
extern uint8_t matter_get_mode(void);
extern esp_err_t matter_notify_product_label_change(const char *product_label);
