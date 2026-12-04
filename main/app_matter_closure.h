/****************************************************************************
 *
 * Copyright (c) 2023-26 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 */
#pragma once

#include "app_matter_comms.h"

// Forward declare the delegate class (defined in app_matter_closure.cpp)
class ClosureDelegate;

// Extern the closure delegate instance
extern ClosureDelegate closure_delegate;


// Extern the cluster instances
extern chip::app::Clusters::ClosureControl::ClosureControlCluster *control_cluster;
extern chip::app::Clusters::ClosureDimension::ClosureDimensionCluster *dimension_cluster;

// Extern the calibrating state flag
extern bool calibrating;

// Extern the calibration task handle
extern TaskHandle_t matter_calibrate_task_handle;

extern void closure_set_control_delegate(uint16_t endpoint_id);
extern void closure_set_dimension_delegate(uint16_t endpoint_id);
extern esp_err_t matter_start_calibration(bool automatic);
extern esp_err_t matter_notify_door_state(gdo_door_state_t door_state);
extern esp_err_t matter_notify_light_state(bool light_on);
extern esp_err_t matter_notify_lock_state(bool lock_on);
extern esp_err_t matter_notify_occupancy_state(bool occupied);
extern esp_err_t matter_notify_obstruction_state(bool obstructed);
