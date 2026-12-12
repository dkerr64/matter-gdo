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

// ESP-Matter SDK include files...
#include <app/clusters/actions-server/ActionsCluster.h>
#include <clusters/Actions/Enums.h>
#include <clusters/Actions/Metadata.h>
#include <esp_matter.h>
#include <esp_matter_cluster.h>
#include <esp_matter_data_model.h>
#include <esp_matter_data_model_provider.h>

// Our project include files...
#include "app_config.h"
#include "app_log.h"
#include "app_matter_actions_cluster.h"
#include "app_utils.h"

static constexpr const char *TAG = "app_matter_actions";

using namespace chip::app;
using namespace chip::app::Clusters;
using namespace chip::app::Clusters::Actions;
using namespace chip::Protocols::InteractionModel;

using namespace esp_matter::cluster;

/****************************************************************************
 * Actions Cluster implementation
 *
 */

// Test action state tracking
static ActionStateEnum test_action_state = ActionStateEnum::kInactive;

#ifdef CONFIG_GDO_ENABLE_SYSLOG
// Syslog state tracking (not used for action state, just for internal tracking)
static bool syslog_enabled = false;
#endif // CONFIG_GDO_ENABLE_SYSLOG
static bool ntp_server_enabled = false;

struct ActionState
{
  uint16_t actionID;
  const char *name; // Human readable string value, max 128 char (assume including null terminator)
  ActionTypeEnum type;
  chip::BitMask<CommandBits> supportedCommands;
  ActionStateEnum (*state)(); // must never be nullptr
  bool (*setState)(ActionStateEnum state);
};

static ActionState action_list[] = {
    {
        .actionID = 0,
        .name = "Test",
        .type = ActionTypeEnum::kOther,
        .supportedCommands =
            chip::BitMask<CommandBits>(CommandBits::kStartAction, CommandBits::kStopAction, CommandBits::kPauseAction),
        .state = []() -> ActionStateEnum
        {
          return test_action_state;
        },
        .setState = [](ActionStateEnum state) -> bool
        {
          test_action_state = state;
          ESP_LOGI(TAG, "Test action state changed to %s", ENUM_NAME(state));
          return true;
        },
    },
    {
        .actionID = 1,
        .name = "Reboot",
        .type = ActionTypeEnum::kOther,
        .supportedCommands = chip::BitMask<CommandBits>(CommandBits::kInstantAction),
        .state = []() -> ActionStateEnum
        {
          return ActionStateEnum::kInactive;
        },
        .setState = [](ActionStateEnum state) -> bool
        {
          if (state == ActionStateEnum::kActive)
          {
            schedule_reboot();
            return true;
          }
          return false;
        },
    },
    {
        .actionID = 2,
        .name = "Reset Door",
        .type = ActionTypeEnum::kOther,
        .supportedCommands = chip::BitMask<CommandBits>(CommandBits::kInstantAction),
        .state = []() -> ActionStateEnum
        {
          return ActionStateEnum::kInactive;
        },
        .setState = [](ActionStateEnum state) -> bool
        {
          if (state == ActionStateEnum::kActive)
          {
            reset_door();
            return true;
          }
          return false;
        },
    },
    {
        .actionID = 3,
        .name = "Factory Reset",
        .type = ActionTypeEnum::kOther,
        .supportedCommands = chip::BitMask<CommandBits>(CommandBits::kInstantAction),
        .state = []() -> ActionStateEnum
        {
          return ActionStateEnum::kInactive;
        },
        .setState = [](ActionStateEnum state) -> bool
        {
          if (state == ActionStateEnum::kActive)
          {
            schedule_factory_reset();
            return true;
          }
          return false;
        },
    },
#ifdef CONFIG_GDO_ENABLE_SYSLOG
    {
        .actionID = 4,
        .name = "Syslog",
        .type = ActionTypeEnum::kOther,
        .supportedCommands = chip::BitMask<CommandBits>(CommandBits::kEnableAction, CommandBits::kDisableAction),
        .state = []() -> ActionStateEnum
        {
          return syslog_enabled ? ActionStateEnum::kActive : ActionStateEnum::kInactive;
        },
        .setState = [](ActionStateEnum state) -> bool
        {
          syslog_enabled = state == ActionStateEnum::kActive;
          app_log_set_syslog_enabled(syslog_enabled);
          write_nvs_int(cfg_syslogEnabled, syslog_enabled ? 1 : 0);
          ESP_LOGI(TAG, "Logging to Syslog server %s at %s", syslog_enabled ? "enabled" : "disabled", localTimeString());
          return true;
        },
    },
#endif // CONFIG_GDO_ENABLE_SYSLOG
    {
        .actionID = 5,
        .name = "NTP Server",
        .type = ActionTypeEnum::kOther,
        .supportedCommands = chip::BitMask<CommandBits>(CommandBits::kEnableAction, CommandBits::kDisableAction),
        .state = []() -> ActionStateEnum
        {
          return ntp_server_enabled ? ActionStateEnum::kActive : ActionStateEnum::kInactive;
        },
        .setState = [](ActionStateEnum state) -> bool
        {
          ntp_server_enabled = state == ActionStateEnum::kActive;
          write_nvs_int(cfg_ntpServerEnabled, ntp_server_enabled ? 1 : 0);
          ESP_LOGI(TAG, "NTP server %s at %s", ntp_server_enabled ? "enabled" : "disabled", localTimeString());
          if (ntp_server_enabled)
          {
            initialize_sntp();
          }
          return true;
        },
    },
};
constexpr size_t kActionCount = sizeof(action_list) / sizeof(action_list[0]);

static ActionState *FindActionById(uint16_t action_id)
{
  for (size_t i = 0; i < kActionCount; ++i)
  {
    if (action_list[i].actionID == action_id)
    {
      return &action_list[i];
    }
  }
  return nullptr;
}

namespace chip {
namespace app {
namespace Clusters {

class DeviceActionsDelegate : public Actions::Delegate
{
public:
  // No actions or endpoint lists are defined yet.
  CHIP_ERROR ReadActionAtIndex(uint16_t index, Actions::ActionStructStorage &action) override
  {
    ESP_LOGD(TAG, "Actions %s called: index %u", __func__, index);

    if (index < kActionCount)
    {
      const ActionState &my_action = action_list[index];
      action.Set(my_action.actionID,
                 CharSpan::fromCharString(my_action.name),
                 my_action.type,
                 0,
                 my_action.supportedCommands,
                 my_action.state());
      return CHIP_NO_ERROR;
    }
    else
    {
      return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED;
    }
  }

  CHIP_ERROR ReadEndpointListAtIndex(uint16_t index, Actions::EndpointListStorage &) override
  {
    ESP_LOGD(TAG, "Actions %s called: index %u", __func__, index);
    return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED;
  }

  bool HaveActionWithId(uint16_t action_id, uint16_t &) override
  {
    ESP_LOGD(TAG, "Actions %s called: action ID %u", __func__, action_id);
    return FindActionById(action_id) != nullptr;
  }

  Status HandleInstantAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    ActionState *action = FindActionById(action_id);
    if (action != nullptr && action->supportedCommands.Has(CommandBits::kInstantAction))
    {
      action->setState(ActionStateEnum::kActive);
      return Status::Success;
    }
    return Status::UnsupportedCommand;
  }

  Status HandleInstantActionWithTransition(uint16_t action_id, uint16_t, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    return Status::UnsupportedCommand;
  }

  Status HandleStartAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    ActionState *action = FindActionById(action_id);
    if (action != nullptr && action->supportedCommands.Has(CommandBits::kStartAction))
    {
      action->setState(ActionStateEnum::kActive);
      return Status::Success;
    }
    return Status::UnsupportedCommand;
  }

  Status HandleStartActionWithDuration(uint16_t action_id, uint32_t, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    return Status::UnsupportedCommand;
  }

  Status HandleStopAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    ActionState *action = FindActionById(action_id);
    if (action != nullptr && action->supportedCommands.Has(CommandBits::kStopAction))
    {
      action->setState(ActionStateEnum::kInactive);
      return Status::Success;
    }
    return Status::UnsupportedCommand;
  }

  Status HandlePauseAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    ActionState *action = FindActionById(action_id);
    if (action != nullptr && action->supportedCommands.Has(CommandBits::kPauseAction))
    {
      action->setState(ActionStateEnum::kPaused);
      return Status::Success;
    }
    return Status::UnsupportedCommand;
  }

  Status HandlePauseActionWithDuration(uint16_t action_id, uint32_t, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    return Status::UnsupportedCommand;
  }

  Status HandleResumeAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    return Status::UnsupportedCommand;
  }

  Status HandleEnableAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    ActionState *action = FindActionById(action_id);
    if (action != nullptr && action->supportedCommands.Has(CommandBits::kEnableAction))
    {
      action->setState(ActionStateEnum::kActive);
      return Status::Success;
    }
    return Status::UnsupportedCommand;
  }

  Status HandleEnableActionWithDuration(uint16_t action_id, uint32_t, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    return Status::UnsupportedCommand;
  }

  Status HandleDisableAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    ActionState *action = FindActionById(action_id);
    if (action != nullptr && action->supportedCommands.Has(CommandBits::kDisableAction))
    {
      action->setState(ActionStateEnum::kInactive);
      return Status::Success;
    }
    return Status::UnsupportedCommand;
  }

  Status HandleDisableActionWithDuration(uint16_t action_id, uint32_t, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    return Status::UnsupportedCommand;
  }
};
} // namespace Clusters
} // namespace app
} // namespace chip

static DeviceActionsDelegate gActionsDelegate;
static LazyRegisteredServerCluster<ActionsCluster> actions_server;

static void actions_state_init()
{
  // Sync syslog enabled state from app_log
#ifdef CONFIG_GDO_ENABLE_SYSLOG
  syslog_enabled = app_log_is_syslog_enabled();
  ESP_LOGI(TAG, "Syslog action state synced: %s", syslog_enabled ? "enabled" : "disabled");
#endif
  // TODO ntp_server_enabled = app_utils_is_ntp_server_enabled();
  ESP_LOGI(TAG, "NTP server action state synced: %s", ntp_server_enabled ? "enabled" : "disabled");
}

static void actions_server_init(chip::EndpointId endpoint_id)
{
  if (!actions_server.IsConstructed())
  {
    actions_server.Create(endpoint_id, gActionsDelegate);
    actions_state_init();
  }

  CHIP_ERROR err = esp_matter::data_model::provider::get_instance().registry().Register(actions_server.Registration());
  if (err != CHIP_NO_ERROR)
  {
    ESP_LOGE(TAG, "Failed to register Actions cluster: %s", chip::ErrorStr(err));
  }
}

static void actions_server_shutdown(chip::EndpointId, ClusterShutdownType shutdown_type)
{
  if (!actions_server.IsConstructed())
    return;

  CHIP_ERROR err = esp_matter::data_model::provider::get_instance().registry().Unregister(&actions_server.Cluster(), shutdown_type);
  if (err != CHIP_NO_ERROR)
  {
    ESP_LOGE(TAG, "Failed to unregister Actions cluster: %s", chip::ErrorStr(err));
  }

  if (shutdown_type == ClusterShutdownType::kPermanentRemove)
    actions_server.Destroy();
}

void app_matter_actions_cluster_create(esp_matter::cluster_t *actions_cluster)
{
  if (!actions_cluster)
    return;

  set_init_and_shutdown_callbacks(actions_cluster, actions_server_init, actions_server_shutdown);
  global::attribute::create_feature_map(actions_cluster, 0);
  global::attribute::create_cluster_revision(actions_cluster, Actions::kRevision);
  actions::attribute::create_action_list(actions_cluster, nullptr, 0, 0);
  actions::attribute::create_endpoint_lists(actions_cluster, nullptr, 0, 0);
  actions::event::create_action_failed(actions_cluster);
  actions::event::create_state_changed(actions_cluster);
  actions::command::create_instant_action(actions_cluster);
  actions::command::create_instant_action_with_transition(actions_cluster);

  ESP_LOGI(TAG, "Actions cluster created on endpoint");
}
