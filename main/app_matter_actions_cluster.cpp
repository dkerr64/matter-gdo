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
#include "app_utils.h"
#include "app_matter_actions_cluster.h"

static constexpr const char *TAG = "app_matter_actions";

using namespace chip::app;
using namespace chip::app::Clusters;
using namespace chip::app::Clusters::Actions;
using namespace chip::Protocols::InteractionModel;

/****************************************************************************
 * Actions Cluster implementation
 *
 */

// Test action IDs
constexpr uint16_t kTestActionId = 1;
#ifdef CONFIG_GDO_ENABLE_SYSLOG
constexpr uint16_t kSyslogActionId = 2;
#endif // CONFIG_GDO_ENABLE_SYSLOG

// Test action state tracking
enum class TestActionState : uint8_t {
  Stopped = 0,
  Running = 1,
  Paused = 2,
};

static TestActionState test_action_state = TestActionState::Stopped;

#ifdef CONFIG_GDO_ENABLE_SYSLOG
// Syslog state tracking (not used for action state, just for internal tracking)
static bool syslog_enabled = false;
#endif // CONFIG_GDO_ENABLE_SYSLOG

namespace chip {
namespace app {
namespace Clusters {

class DeviceActionsDelegate : public Actions::Delegate {
public:
  // No actions or endpoint lists are defined yet.
  CHIP_ERROR ReadActionAtIndex(uint16_t index, Actions::ActionStructStorage &action) override
  {
    ESP_LOGI(TAG, "Actions %s called: index %u", __func__, index);

    if (index == 0)
    {
      // Map internal TestActionState to Matter ActionStateEnum
      ActionStateEnum matterState;
      switch (test_action_state)
      {
      case TestActionState::Running:
        matterState = ActionStateEnum::kActive;
        break;
      case TestActionState::Paused:
        matterState = ActionStateEnum::kPaused;
        break;
      case TestActionState::Stopped:
      default:
        matterState = ActionStateEnum::kInactive;
        break;
      }

      // Populate the action metadata
      action.Set(kTestActionId,                    // actionID = 1
                 CharSpan::fromCharString("Test"), // action name
                 ActionTypeEnum::kOther,           // action type
                 0,                                // endpointListID (0 = whole device)
                 BitMask<CommandBits>(CommandBits::kStartAction, CommandBits::kStopAction, CommandBits::kPauseAction),
                 matterState // current state (synced with test_action_state)
      );

      ESP_LOGI(TAG, "Returning Test action (ID:%u, Name:Test, State:%u)", kTestActionId, static_cast<uint8_t>(matterState));

      return CHIP_NO_ERROR;
    }
#ifdef CONFIG_GDO_ENABLE_SYSLOG
    if (index == 1)
    {
      // Syslog action - use Inactive/Active to represent disabled/enabled
      ActionStateEnum matterState = syslog_enabled ? ActionStateEnum::kActive : ActionStateEnum::kInactive;

      action.Set(kSyslogActionId,                    // actionID = 2
                 CharSpan::fromCharString("Syslog"), // action name
                 ActionTypeEnum::kOther,             // action type
                 0,                                  // endpointListID (0 = whole device)
                 BitMask<CommandBits>(CommandBits::kEnableAction, CommandBits::kDisableAction),
                 matterState // Inactive = disabled, Active = enabled
      );

      ESP_LOGI(TAG, "Returning Syslog action (ID:%u, Name:Syslog, State:%u)", kSyslogActionId, static_cast<uint8_t>(matterState));

      return CHIP_NO_ERROR;
    }
#endif // CONFIG_GDO_ENABLE_SYSLOG
    return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED;
  }
  CHIP_ERROR ReadEndpointListAtIndex(uint16_t index, Actions::EndpointListStorage &) override
  {
    ESP_LOGI(TAG, "Actions %s called: index %u", __func__, index);
    return CHIP_ERROR_PROVIDER_LIST_EXHAUSTED;
  }
  bool HaveActionWithId(uint16_t action_id, uint16_t &) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
#ifdef CONFIG_GDO_ENABLE_SYSLOG
    return action_id == kTestActionId || action_id == kSyslogActionId;
#else
    return action_id == kTestActionId;
#endif // CONFIG_GDO_ENABLE_SYSLOG
  }

  Status HandleInstantAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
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
    if (action_id == kTestActionId)
    {
      test_action_state = TestActionState::Running;
      ESP_LOGI(TAG, "Test action started - state is now RUNNING");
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
    if (action_id == kTestActionId)
    {
      test_action_state = TestActionState::Stopped;
      ESP_LOGI(TAG, "Test action stopped - state is now STOPPED");
      return Status::Success;
    }
    return Status::UnsupportedCommand;
  }

  Status HandlePauseAction(uint16_t action_id, Optional<uint32_t>) override
  {
    ESP_LOGI(TAG, "Actions %s called: action ID %u", __func__, action_id);
    if (action_id == kTestActionId)
    {
      test_action_state = TestActionState::Paused;
      ESP_LOGI(TAG, "Test action paused - state is now PAUSED");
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
#ifdef CONFIG_GDO_ENABLE_SYSLOG
    if (action_id == kSyslogActionId)
    {
      syslog_enabled = true;
      app_log_set_syslog_enabled(true);
      write_nvs_int(cfg_syslogEnabled, 1);
      ESP_LOGI(TAG, "Logging to Syslog server enabled at %s", localTimeString());
      return Status::Success;
    }
#endif // CONFIG_GDO_ENABLE_SYSLOG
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
#ifdef CONFIG_GDO_ENABLE_SYSLOG
    if (action_id == kSyslogActionId)
    {
      ESP_LOGI(TAG, "Logging to Syslog server disabled at %s", localTimeString());
      syslog_enabled = false;
      app_log_set_syslog_enabled(false);
      write_nvs_int(cfg_syslogEnabled, static_cast<int32_t>(0));
      return Status::Success;
    }
#endif // CONFIG_GDO_ENABLE_SYSLOG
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
}

static void actions_server_init(chip::EndpointId endpoint_id)
{
  if (!actions_server.IsConstructed())
  {
    actions_server.Create(endpoint_id, gActionsDelegate);
    actions_state_init();
  }

  CHIP_ERROR err = esp_matter::data_model::provider::get_instance().registry().Register(actions_server.Registration());
  ABORT_APP_ON_FAILURE(err == CHIP_NO_ERROR, ESP_LOGE(TAG, "Failed to register Actions cluster: %" CHIP_ERROR_FORMAT, err.Format()));
}

static void actions_server_shutdown(chip::EndpointId, ClusterShutdownType shutdown_type)
{
  if (!actions_server.IsConstructed())
    return;

  CHIP_ERROR err = esp_matter::data_model::provider::get_instance().registry().Unregister(&actions_server.Cluster(), shutdown_type);
  ABORT_APP_ON_FAILURE(err == CHIP_NO_ERROR, ESP_LOGE(TAG, "Failed to unregister Actions cluster: %" CHIP_ERROR_FORMAT, err.Format()));
  if (shutdown_type == ClusterShutdownType::kPermanentRemove)
    actions_server.Destroy();
}

void app_matter_actions_cluster_create(esp_matter::cluster_t *actions_cluster)
{
  if (!actions_cluster)
    return;

  ABORT_APP_ON_FAILURE(esp_matter::cluster::set_init_and_shutdown_callbacks(actions_cluster, actions_server_init, actions_server_shutdown) == ESP_OK, ESP_LOGE(TAG, "Failed to set Actions cluster callbacks"));
  ABORT_APP_ON_FAILURE(esp_matter::cluster::global::attribute::create_feature_map(actions_cluster, 0), ESP_LOGE(TAG, "Failed to create Actions feature map"));
  ABORT_APP_ON_FAILURE(esp_matter::cluster::global::attribute::create_cluster_revision(actions_cluster, Actions::kRevision), ESP_LOGE(TAG, "Failed to create Actions cluster revision"));
  ABORT_APP_ON_FAILURE(esp_matter::cluster::actions::attribute::create_action_list(actions_cluster, nullptr, 0, 0), ESP_LOGE(TAG, "Failed to create action list"));
  ABORT_APP_ON_FAILURE(esp_matter::cluster::actions::attribute::create_endpoint_lists(actions_cluster, nullptr, 0, 0), ESP_LOGE(TAG, "Failed to create endpoint lists"));
  ABORT_APP_ON_FAILURE(esp_matter::cluster::actions::event::create_action_failed(actions_cluster), ESP_LOGE(TAG, "Failed to create action failed event"));
  ABORT_APP_ON_FAILURE(esp_matter::cluster::actions::event::create_state_changed(actions_cluster), ESP_LOGE(TAG, "Failed to create action state changed event"));

  LOG_ON_FALSE(esp_matter::cluster::actions::command::create_instant_action(actions_cluster), "Failed to create instant action command");
  LOG_ON_FALSE(esp_matter::cluster::actions::command::create_instant_action_with_transition(actions_cluster), "Failed to create instant action with transition command");

  ESP_LOGI(TAG, "Actions cluster created on endpoint");
}
