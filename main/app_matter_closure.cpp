/****************************************************************************
 *
 * Copyright (c) 2023-26 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 */
#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE

// ESP-IDF include files...
#include <esp_check.h>
#include <esp_err.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// Our project include files...
#include "app_config.h"
#include "app_driver_gdo.h"
#include "app_log.h"
#include "app_matter_closure.h"
#include "app_matter_comms.h"
#include "app_utils.h"

static constexpr const char *TAG = "app_matter_closure";
static bool matter_closure_init_done = false;

using namespace chip::app;
using namespace chip::app::DataModel;
using namespace chip::app::Clusters;
using namespace chip::app::Clusters::ClosureControl;
using namespace chip::app::Clusters::ClosureDimension;
using namespace chip::Protocols::InteractionModel;
using namespace chip::app::Clusters::ModeSelect;

using namespace esp_matter;
using namespace esp_matter::attribute;

using chip::Optional;
using chip::ElapsedS;

/****************************************************************************
 * Global closure cluster instances and state
 *
 */
ClosureControlCluster *control_cluster = nullptr;
ClosureDimensionCluster *dimension_cluster = nullptr;

TaskHandle_t matter_calibrate_task_handle = nullptr;
bool calibrating = false;
static uint32_t expected_calibration_ms = 0;
static constexpr const uint32_t DEFAULT_EXPECTED_CALIBRATION_MS = 120 * 1000;

/****************************************************************************
 * Calibration task
 *
 */
static void matter_calibrate_task(void *arg)
{
  enum class CalState {
    kStart,       // Determine initial door state
    kInitOpening, // Door position unknown, moving to fully open
    kOpen1,       // Door started closed: open first...
    kClose2,      // ...then close
    kClose1,      // Door started open (or was initialized open): close first...
    kOpen2,       // ...then open
    kComplete,
    kFailed
  };
  constexpr TickType_t kMoveTimeout = pdMS_TO_TICKS(120 * 1000);

  // Issue a command, then block until a door state notification arrives.
  // Returns true if the door ended in the expected state.
  enum class Move { to_open, to_closed };
  auto move_door = [](Move move) -> bool
  {
    const gdo_door_state_t expected = (move == Move::to_open) ? GDO_DOOR_STATE_OPEN : GDO_DOOR_STATE_CLOSED;
    ulTaskNotifyTake(pdTRUE, 0); // discard any stale notification
    if (move == Move::to_open)
      gdo_door_open();
    else
      gdo_door_close();
    if (ulTaskNotifyTake(pdTRUE, kMoveTimeout) == 0)
    {
      ESP_LOGE(TAG, "Calibration timed out waiting for door to be %s", ENUM_NAME(expected));
      return false;
    }
    if (gdo_status.door != expected)
    {
      ESP_LOGE(TAG, "Calibration expected door %s but got %s", ENUM_NAME(expected), ENUM_NAME(gdo_status.door));
      return false;
    }
    return true;
  };

  calibrating = true;
  CalState state = CalState::kStart;

  while (state != CalState::kComplete && state != CalState::kFailed)
  {
    switch (state)
    {
    case CalState::kStart:
      if (gdo_status.door == GDO_DOOR_STATE_CLOSED)
      {
        ESP_LOGI(TAG, "Door is fully closed, calibrating open then close");
        state = CalState::kOpen1;
      }
      else if (gdo_status.door == GDO_DOOR_STATE_OPEN)
      {
        ESP_LOGI(TAG, "Door is fully open, calibrating close then open");
        state = CalState::kClose1;
      }
      else
      {
        ESP_LOGI(TAG, "Door position unknown, moving to fully open first");
        state = CalState::kInitOpening;
      }
      break;
    case CalState::kInitOpening:
      state = move_door(Move::to_open) ? CalState::kClose1 : CalState::kFailed;
      break;
    case CalState::kOpen1:
      state = move_door(Move::to_open) ? CalState::kClose2 : CalState::kFailed;
      break;
    case CalState::kClose2:
      state = move_door(Move::to_closed) ? CalState::kComplete : CalState::kFailed;
      break;
    case CalState::kClose1:
      state = move_door(Move::to_closed) ? CalState::kOpen2 : CalState::kFailed;
      break;
    case CalState::kOpen2:
      state = move_door(Move::to_open) ? CalState::kComplete : CalState::kFailed;
      break;
    default:
      state = CalState::kFailed;
      break;
    }
  }

  if (state == CalState::kComplete)
    ESP_LOGI(TAG, "Calibration complete");
  else
    ESP_LOGE(TAG, "Calibration failed");

  calibrating = false;
  matter_notify_door_state(gdo_status.door);

  vTaskDelete(NULL);
}

/****************************************************************************
 * Closure Cluster Delegate
 *
 */
class ClosureDelegate : public ClosureControlClusterDelegate, public ClosureDimensionClusterDelegate {
private:
  static constexpr const char *TAG = "app_matter_closure";

public:
  Status HandleStopCommand() override
  {
    ESP_LOGI(TAG, "HandleStopCommand called");
    gdo_door_stop();
    return Status::Success;
  }

  Status HandleMoveToCommand(const Optional<TargetPositionEnum> &position, const Optional<bool> &latch, const Optional<Globals::ThreeLevelAutoEnum> &speed) override
  {
    if (position.HasValue())
    {
      using TargetPositionEnum = chip::app::Clusters::ClosureControl::TargetPositionEnum;
      switch (position.Value())
      {
      case TargetPositionEnum::kMoveToFullyClosed:
        ESP_LOGI(TAG, "Target position: kMoveToFullyClosed");
        gdo_door_close();
        break;
      case TargetPositionEnum::kMoveToFullyOpen:
        ESP_LOGI(TAG, "Target position: kMoveToFullyOpen");
        gdo_door_open();
        break;
      case TargetPositionEnum::kMoveToPedestrianPosition:
        ESP_LOGW(TAG, "TODO: Unsupported Target position: kMoveToPedestrianPosition");
        break;
      case TargetPositionEnum::kMoveToVentilationPosition:
        ESP_LOGW(TAG, "TODO: Unsupported Target position: kMoveToVentilationPosition");
        break;
      case TargetPositionEnum::kMoveToSignaturePosition:
        ESP_LOGW(TAG, "TODO: Target position: kMoveToSignaturePosition");
        break;
      default:
        ESP_LOGW(TAG, "Unknown target position");
        break;
      }
    }
    return Status::Success;
  }

  Status HandleCalibrateCommand() override { return Calibrate(false); }

  Status Calibrate(bool automatic)
  {
    if (calibrating)
    {
      ESP_LOGW(TAG, "Calibration already in progress");
      return Status::Failure;
    }
    if (!IsReadyToMove())
    {
      ESP_LOGE(TAG, "Door is not ready to move for automatic calibration");
      return Status::Failure;
    }
#if defined(CONFIG_FREERTOS_UNICORE) || defined(NO_CORE_PINNING)
    if (xTaskCreate(matter_calibrate_task, "matter_calibrate_task", 4096, NULL, 14, &matter_calibrate_task_handle) != pdPASS)
#else
    if (xTaskCreatePinnedToCore(matter_calibrate_task, "matter_calibrate_task", 4096, NULL, 14, &matter_calibrate_task_handle, 1) != pdPASS)
#endif
    {
      ESP_LOGE(TAG, "Failed to start calibration task");
      return Status::Failure;
    }
    return Status::Success;
  }

  bool IsReadyToMove() override
  {
    gdo_get_status(&gdo_status);
    // Door must not be obstructed and must be in OPEN/CLOSED/STOPPED state
    if (gdo_status.obstruction)
      return false;
    if (gdo_status.door != GDO_DOOR_STATE_OPEN && gdo_status.door != GDO_DOOR_STATE_CLOSED && gdo_status.door != GDO_DOOR_STATE_STOPPED)
      return false;
    return true;
  }

  ElapsedS GetCalibrationCountdownTime() override
  {
    // We don't know exactly how long the calibration will take, so we estimate it as twice
    // the sum of previous recorded open and close durations (if known, else will be zero)
    ESP_LOGD(TAG, "GetCalibrationCountdownTime called, using %u ms", expected_calibration_ms);
    return ElapsedS((expected_calibration_ms + 500) / 1000);
  }

  ElapsedS GetMovingCountdownTime() override
  {
    chip::app::DataModel::Nullable<GenericOverallTargetState> state = control_cluster->GetOverallTargetState();
    TargetPositionEnum position = (!state.IsNull()) ? state.Value().position.Value().Value() : TargetPositionEnum::kUnknownEnumValue;
    if (position == TargetPositionEnum::kMoveToFullyOpen)
    {
      ESP_LOGD(TAG, "GetMovingCountdownTime called, expected open duration %u ms", gdo_status.open_ms);
      return ElapsedS((gdo_status.open_ms + 500) / 1000);
    }
    else if (position == TargetPositionEnum::kMoveToFullyClosed)
    {
      ESP_LOGD(TAG, "GetMovingCountdownTime called, expected close duration %u ms", gdo_status.close_ms);
      return ElapsedS((gdo_status.close_ms + 500) / 1000);
    }
    else
    {
      ESP_LOGW(TAG, "GetMovingCountdownTime called but target position invalid");
      return ElapsedS(0);
    }
  }

  ElapsedS GetWaitingForMotionCountdownTime() override
  {
    // If we have a delay before starting to open or close the door then we should report the length of that delay here.
    // Examples would be a timed delay (with beeping / light flashing)before the door starts moving after receiving a command.
    // TODO: Currently, we don't have such information, so we return 0.
    ESP_LOGD(TAG, "GetWaitingForMotionCountdownTime called");
    return ElapsedS(0);
  }

  Status HandleSetTarget(const Optional<uint16_t> &position, const Optional<bool> &latch, const Optional<Globals::ThreeLevelAutoEnum> &speed) override
  {
    if (position.HasValue())
    {
      ESP_LOGW(TAG, "TODO: HandleSetTarget called with value %d", position.Value());
    }
    return Status::Success;
  }

  Status HandleStep(const StepDirectionEnum &direction, const uint16_t &numberOfSteps, const Optional<Globals::ThreeLevelAutoEnum> &speed) override
  {
    ESP_LOGW(TAG, "TODO: HandleStep called with direction %s", ENUM_NAME(direction));
    return Status::Success;
  }
};

ClosureDelegate closure_delegate;

/****************************************************************************
 * Public API
 *
 */
esp_err_t matter_start_calibration(bool automatic)
{
  return closure_delegate.Calibrate(automatic) == Status::Success ? ESP_OK : ESP_FAIL;
}

void closure_set_control_delegate(uint16_t endpoint_id)
{
  matter_closure_init_done = true;
  MatterClosureControlSetDelegate(endpoint_id, closure_delegate);
}

void closure_set_dimension_delegate(uint16_t endpoint_id)
{
  matter_closure_init_done = true;
  MatterClosureDimensionSetDelegate(endpoint_id, closure_delegate);
}

/****************************************************************************
 * Helper functions used internally to update Matter attributes
 *
 */

static void set_main_state(MainStateEnum context)
{
  CHIP_ERROR err = CHIP_NO_ERROR;
  MainStateEnum state = control_cluster->GetMainState();
  if (state != context)
  {
    ESP_LOGD(TAG, "Main state: %s, change to: %s", ENUM_NAME(state), ENUM_NAME(context));
  }
  err = control_cluster->SetMainState(context);
  if (err != CHIP_NO_ERROR)
  {
    ESP_LOGE(TAG, "Failed to set MainState: %" CHIP_ERROR_FORMAT, err.Format());
  }
}

static void set_current_state(CurrentPositionEnum context)
{
  CHIP_ERROR err = CHIP_NO_ERROR;
  Nullable<GenericOverallCurrentState> state = control_cluster->GetOverallCurrentState();
  CurrentPositionEnum position = (!state.IsNull()) ? state.Value().position.Value().Value() : CurrentPositionEnum::kUnknownEnumValue;
  static uint32_t previous_door_position = UINT32_MAX;
  if (position != context || previous_door_position != gdo_status.door_position)
  {
    ESP_LOGD(TAG, "Current position: %s, change to: %s (%u%%)", ENUM_NAME(position), ENUM_NAME(context), gdo_status.door_position / 100);
    previous_door_position = gdo_status.door_position;
  }

  if (context == CurrentPositionEnum::kUnknownEnumValue)
  {
    if ((err = control_cluster->SetOverallCurrentState(Nullable<GenericOverallCurrentState>(chip::NullOptional))) == CHIP_NO_ERROR)
      err = dimension_cluster->SetCurrentState(Nullable<GenericDimensionStateStruct>(chip::NullOptional));
  }
  else
  {
    chip::Percent100ths posValue = (context == CurrentPositionEnum::kPartiallyOpened) ? gdo_status.door_position : (context == CurrentPositionEnum::kFullyOpened) ? 0 : 10000;
    GenericOverallCurrentState state(chip::Optional(MakeNullable(context)), chip::NullOptional, chip::NullOptional, chip::NullOptional);
    GenericDimensionStateStruct dimension(chip::Optional(chip::app::DataModel::MakeNullable(posValue)), chip::NullOptional, chip::NullOptional);
    if ((err = control_cluster->SetOverallCurrentState(Nullable<GenericOverallCurrentState>(state))) == CHIP_NO_ERROR)
      err = dimension_cluster->SetCurrentState(Nullable<GenericDimensionStateStruct>(dimension));
  }

  if (err != CHIP_NO_ERROR)
  {
    ESP_LOGE(TAG, "Failed to set OverallCurrentState: %" CHIP_ERROR_FORMAT, err.Format());
  }
}

static void set_overall_target_state(TargetPositionEnum context)
{
  CHIP_ERROR err = CHIP_NO_ERROR;
  Nullable<GenericOverallTargetState> state = control_cluster->GetOverallTargetState();
  TargetPositionEnum position = (!state.IsNull()) ? state.Value().position.Value().Value() : TargetPositionEnum::kUnknownEnumValue;
  if (position != context)
  {
    ESP_LOGD(TAG, "Target position: %s, change to: %s", ENUM_NAME(position), ENUM_NAME(context));
  }
  if (context == TargetPositionEnum::kUnknownEnumValue)
  {
    if ((err = control_cluster->SetOverallTargetState(Nullable<GenericOverallTargetState>(chip::NullOptional))) == CHIP_NO_ERROR)
      err = dimension_cluster->SetTargetState(Nullable<GenericDimensionStateStruct>(chip::NullOptional));
  }
  else
  {
    GenericOverallTargetState state(chip::Optional(MakeNullable(context)), chip::NullOptional, chip::NullOptional);
    chip::Percent100ths posValue = (context == TargetPositionEnum::kMoveToFullyOpen) ? 0 : 10000;
    GenericDimensionStateStruct dimension(chip::Optional(chip::app::DataModel::MakeNullable(posValue)), chip::NullOptional, chip::NullOptional);
    if ((err = control_cluster->SetOverallTargetState(Nullable<GenericOverallTargetState>(state))) == CHIP_NO_ERROR)
      err = dimension_cluster->SetTargetState(Nullable<GenericDimensionStateStruct>(dimension));
  }
  if (err != CHIP_NO_ERROR)
  {
    ESP_LOGE(TAG, "Failed to set OverallTargetState: %" CHIP_ERROR_FORMAT, err.Format());
  }
}

esp_err_t matter_notify_light_state(bool light_on)
{
  if (!matter_closure_init_done)
    return ESP_OK;

  ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                      [](intptr_t arg)
                                      {
                                        esp_matter_attr_val_t val;
                                        attribute::get_val(attribute::get(light_endpoint_id, OnOff::Id, OnOff::Attributes::OnOff::Id), &val);
                                        ESP_LOGD(TAG, "Current light state: %s, set to %s", val.val.b ? "ON" : "OFF", arg ? "ON" : "OFF");
                                        val.val.b = arg;
                                        // report() will not call callbacks, but will inform clients of the change.
                                        attribute::report(light_endpoint_id, OnOff::Id, OnOff::Attributes::OnOff::Id, &val);
                                      },
                                      light_on));
  return ESP_OK;
}

esp_err_t matter_notify_lock_state(bool lock_on)
{
  if (!matter_closure_init_done)
    return ESP_OK;

  ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                      [](intptr_t arg)
                                      {
                                        esp_matter_attr_val_t val;
                                        attribute::get_val(attribute::get(lock_endpoint_id, DoorLock::Id, DoorLock::Attributes::LockState::Id), &val);
                                        ESP_LOGD(TAG, "Current Remotes lock state: %s, set to %s", val.val.b ? "ON" : "OFF", arg ? "ON" : "OFF");
                                        val.val.b = arg;
                                        // report() will not call callbacks, but will inform clients of the change.
                                        attribute::report(lock_endpoint_id, DoorLock::Id, DoorLock::Attributes::LockState::Id, &val);
                                      },
                                      lock_on));
  return ESP_OK;
}

esp_err_t matter_notify_occupancy_state(bool occupied)
{
  if (!matter_closure_init_done)
    return ESP_OK;

  ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                      [](intptr_t arg)
                                      {
                                        esp_matter_attr_val_t val = esp_matter_bitmap8(arg ? chip::to_underlying(OccupancySensing::OccupancyBitmap::kOccupied) : 0);
                                        ESP_LOGD(TAG, "Set occupancy state to %s", arg ? "OCCUPIED" : "UNOCCUPIED");
                                        // report() will not call callbacks, but will inform clients of the change.
                                        attribute::report(occupancy_endpoint_id, OccupancySensing::Id, OccupancySensing::Attributes::Occupancy::Id, &val);
                                      },
                                      occupied));
  return ESP_OK;
}

esp_err_t matter_notify_door_state(gdo_door_state_t door_state)
{
  if (!matter_closure_init_done)
    return ESP_OK;

  Nullable<GenericOverallCurrentState> state = control_cluster->GetOverallCurrentState();
  CurrentPositionEnum current_position = (!state.IsNull()) ? state.Value().position.Value().Value() : CurrentPositionEnum::kUnknownEnumValue;

  switch (door_state)
  {
  case GDO_DOOR_STATE_OPEN:
    // Set MainState to stopped, OverallCurrentState to fully open, and
    // OverallTargetState to NULL.
    {
      if (calibrating && current_position != CurrentPositionEnum::kFullyOpened)
      {
        // Sometimes we get a "duplicate" open event, so only notify if we're not already fully opened.
        xTaskNotifyGive(matter_calibrate_task_handle);
      }
      ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                          [](intptr_t arg)
                                          {
                                            set_main_state(calibrating ? MainStateEnum::kCalibrating : MainStateEnum::kStopped);
                                            set_current_state(CurrentPositionEnum::kFullyOpened);
                                            set_overall_target_state(TargetPositionEnum::kUnknownEnumValue);
                                          }));
      break;
    }
  case GDO_DOOR_STATE_CLOSED:
    // Set MainState to stopped, OverallCurrentState to fully closed, and
    // OverallTargetState to NULL.
    {
      if (calibrating && current_position != CurrentPositionEnum::kFullyClosed)
      {
        // Sometimes we get a "duplicate" closed event, so only notify if we're not already fully closed.
        xTaskNotifyGive(matter_calibrate_task_handle);
      }
      ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                          [](intptr_t arg)
                                          {
                                            set_main_state(calibrating ? MainStateEnum::kCalibrating : MainStateEnum::kStopped);
                                            set_current_state(CurrentPositionEnum::kFullyClosed);
                                            set_overall_target_state(TargetPositionEnum::kUnknownEnumValue);
                                          }));
      break;
    }
  case GDO_DOOR_STATE_STOPPED:
    // Set MainState to stopped, OverallCurrentState to partially opened, and
    // OverallTargetState to NULL.
    {
      if (calibrating)
      {
        xTaskNotifyGive(matter_calibrate_task_handle);
      }
      ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                          [](intptr_t arg)
                                          {
                                            set_main_state(calibrating ? MainStateEnum::kCalibrating : MainStateEnum::kStopped);
                                            set_current_state(CurrentPositionEnum::kPartiallyOpened);
                                            set_overall_target_state(TargetPositionEnum::kUnknownEnumValue);
                                          }));
      break;
    }
  case GDO_DOOR_STATE_OPENING:
    // Set MainState to moving (unless calibrating), OverallCurrentState to
    // partially opened, and OverallTargetState to move to fully open.
    {
      ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                          [](intptr_t arg)
                                          {
                                            set_main_state(calibrating ? MainStateEnum::kCalibrating : MainStateEnum::kMoving);
                                            set_current_state(CurrentPositionEnum::kPartiallyOpened);
                                            set_overall_target_state(TargetPositionEnum::kMoveToFullyOpen);
                                          }));
      break;
    }
  case GDO_DOOR_STATE_CLOSING:
    // Set MainState to moving (unless calibrating), OverallCurrentState to
    // partially opened, and OverallTargetState to move to fully closed.
    {
      ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                          [](intptr_t arg)
                                          {
                                            set_main_state(calibrating ? MainStateEnum::kCalibrating : MainStateEnum::kMoving);
                                            set_current_state(CurrentPositionEnum::kPartiallyOpened);
                                            set_overall_target_state(TargetPositionEnum::kMoveToFullyClosed);
                                          }));
      break;
    }
  default:
    return ESP_ERR_INVALID_ARG;
  }

  return ESP_OK;
}

esp_err_t matter_notify_obstruction_state(bool obstructed)
{
  esp_err_t err = ESP_OK;
  if (!matter_closure_init_done)
    return err;

  ChipLogIfFalse(CHIP_NO_ERROR == chip::DeviceLayer::PlatformMgr().ScheduleWork(
                                      [](intptr_t arg)
                                      {
                                        // ClosureControlCluster *cluster = ClosureControl::GetClusterInstance(closure_endpoint_id);
                                        if (arg)
                                        {
                                          //  Obstruction detected
                                          ChipLogIfFalse(CHIP_NO_ERROR == control_cluster->AddErrorToCurrentErrorList(ClosureErrorEnum::kBlockedBySensor));
                                          set_main_state(MainStateEnum::kError);
                                        }
                                        else
                                        {
                                          control_cluster->ClearCurrentErrorList();
                                          set_main_state(MainStateEnum::kStopped);
                                        }
                                      },
                                      obstructed));

  return err;
}