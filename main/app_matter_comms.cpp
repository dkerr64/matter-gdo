/****************************************************************************
 *
 * Copyright (c) 2023-26 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 */
#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE

#define CHIP_CONFIG_ENABLE_CONDITION_LOGGING 1
// C/C++ language include files...

// ESP-IDF include files...
#include <esp_check.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_netif.h>

// Our project include files...
#include "app_config.h"
#include "app_driver_gdo.h"
#include "app_log.h"
#include "app_matter_actions_cluster.h"
#include "app_matter_closure.h"
#include "app_matter_comms.h"
#include "app_utils.h"

// Set namespaces for convenience...
using namespace esp_matter;
// using namespace esp_matter::cluster;
using namespace esp_matter::endpoint;
using namespace esp_matter::attribute;

using namespace chip::app;
using namespace chip::app::DataModel;
using namespace chip::app::Clusters;
using namespace chip::app::Clusters::Globals;
using namespace chip::app::Clusters::OccupancySensing;

using namespace chip::app::Clusters::ModeSelect;

/****************************************************************************
 * Global storage definitions
 *
 */
static constexpr const char *TAG = "app_matter_comms";
bool matter_comms_init_done = false;

uint16_t closure_endpoint_id = 0;
uint16_t dimension_endpoint_id = 0;
uint16_t light_endpoint_id = 0;
uint16_t lock_endpoint_id = 0;
uint16_t mode_select_endpoint_id = 0;
uint16_t occupancy_endpoint_id = 0;

static OccupancySensingCluster *occupancy_cluster = nullptr;

constexpr uint16_t k_timeout_seconds = 300;

/****************************************************************************
 * Callbacks
 *
 */

void emberAfDoorLockClusterInitCallback(chip::EndpointId) {}

bool emberAfPluginDoorLockOnDoorLockCommand(chip::EndpointId, const chip::app::DataModel::Nullable<chip::FabricIndex> &,
                                            const chip::app::DataModel::Nullable<chip::NodeId> &,
                                            const chip::Optional<chip::ByteSpan> &,
                                            chip::app::Clusters::DoorLock::OperationErrorEnum &error)
{
  esp_err_t result = gdo_lock();
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Failed to queue GDO lock command: %s", esp_err_to_name(result));
    error = chip::app::Clusters::DoorLock::OperationErrorEnum::kUnspecified;
    return false;
  }

  ESP_LOGI(TAG, "Queued GDO lock command");
  return true;
}

bool emberAfPluginDoorLockOnDoorUnlockCommand(chip::EndpointId, const chip::app::DataModel::Nullable<chip::FabricIndex> &,
                                              const chip::app::DataModel::Nullable<chip::NodeId> &,
                                              const chip::Optional<chip::ByteSpan> &,
                                              chip::app::Clusters::DoorLock::OperationErrorEnum &error)
{
  esp_err_t result = gdo_unlock();
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Failed to queue GDO unlock command: %s", esp_err_to_name(result));
    error = chip::app::Clusters::DoorLock::OperationErrorEnum::kUnspecified;
    return false;
  }

  ESP_LOGI(TAG, "Queued GDO unlock command");
  return true;
}

static esp_err_t app_identification_cb(identification::callback_type_t type, uint16_t endpoint_id, uint8_t effect_id,
                                       uint8_t effect_variant, void *priv_data)
{
  ESP_LOGI(TAG, "Identification callback: type: %u, effect: %u, variant: %u", type, effect_id, effect_variant);
  return ESP_OK;
}

// esp_matter has no generic accessor, so widen the value according to its type (for logging).
static int64_t attr_val_as_int64(const esp_matter_attr_val_t *val)
{
  switch (val->get_storage_type())
  {
  case ESP_MATTER_VAL_TYPE_BOOLEAN:
    return val->val.b;
  case ESP_MATTER_VAL_TYPE_INT8:
    return val->val.i8;
  case ESP_MATTER_VAL_TYPE_UINT8:
    return val->val.u8;
  case ESP_MATTER_VAL_TYPE_INT16:
    return val->val.i16;
  case ESP_MATTER_VAL_TYPE_UINT16:
    return val->val.u16;
  case ESP_MATTER_VAL_TYPE_INT32:
    return val->val.i32;
  case ESP_MATTER_VAL_TYPE_UINT32:
    return val->val.u32;
  case ESP_MATTER_VAL_TYPE_INT64:
    return val->val.i64;
  case ESP_MATTER_VAL_TYPE_UINT64:
    return (int64_t)val->val.u64;
  default:
    return 0; // float, strings, arrays etc. are not integers
  }
}

// Endpoint IDs are assigned at runtime, so compare against the ones we created.
static const char *endpoint_name(uint16_t endpoint_id)
{
  if (endpoint_id == 0)
    return "root";
  if (endpoint_id == closure_endpoint_id)
    return "closure";
  if (endpoint_id == dimension_endpoint_id)
    return "dimension";
  if (endpoint_id == light_endpoint_id)
    return "light";
  if (endpoint_id == lock_endpoint_id)
    return "lock";
  if (endpoint_id == mode_select_endpoint_id)
    return "mode_select";
  if (endpoint_id == occupancy_endpoint_id)
    return "occupancy";
  return "unknown";
}

static const char *cluster_name(uint32_t cluster_id)
{
  switch (cluster_id)
  {
  case BasicInformation::Id:
    return "BasicInformation";
  case ClosureControl::Id:
    return "ClosureControl";
  case ClosureDimension::Id:
    return "ClosureDimension";
  case DoorLock::Id:
    return "DoorLock";
  case ModeSelect::Id:
    return "ModeSelect";
  case OccupancySensing::Id:
    return "OccupancySensing";
  case OnOff::Id:
    return "OnOff";
  default:
    return "unknown";
  }
}

// Attribute IDs are only unique within a cluster, so the cluster is needed too.
static const char *attribute_name(uint32_t cluster_id, uint32_t attribute_id)
{
  // Global attributes common to every cluster
  switch (attribute_id)
  {
  case 0xFFFC:
    return "FeatureMap";
  case 0xFFFD:
    return "ClusterRevision";
  default:
    break;
  }

  switch (cluster_id)
  {
  case ClosureDimension::Id:
    if (attribute_id == ClosureDimension::Attributes::Resolution::Id)
      return "Resolution";
    if (attribute_id == ClosureDimension::Attributes::StepValue::Id)
      return "StepValue";
    break;
  case DoorLock::Id:
    if (attribute_id == DoorLock::Attributes::LockState::Id)
      return "LockState";
    break;
  case ModeSelect::Id:
    if (attribute_id == ModeSelect::Attributes::CurrentMode::Id)
      return "CurrentMode";
    break;
  case OccupancySensing::Id:
    if (attribute_id == OccupancySensing::Attributes::Occupancy::Id)
      return "Occupancy";
    if (attribute_id == OccupancySensing::Attributes::HoldTime::Id)
      return "HoldTime";
    break;
  case OnOff::Id:
    if (attribute_id == OnOff::Attributes::OnOff::Id)
      return "OnOff";
    break;
  default:
    break;
  }
  return "unknown";
}

// This callback is called for every attribute update. The callback
// implementation shall handle the desired attributes and return an appropriate
// error code. If the attribute is not of your interest, please do not return an
// error code and strictly return ESP_OK.
static esp_err_t app_attribute_update_cb(attribute::callback_type_t type, uint16_t endpoint_id, uint32_t cluster_id,
                                         uint32_t attribute_id, esp_matter_attr_val_t *val, void *priv_data)
{
  uint32_t int_val = static_cast<uint32_t>(attr_val_as_int64(val));
  ESP_LOGI(TAG,
           "Attribute %s, endpoint: %u (%s), cluster: 0x%04x (%s), attribute: 0x%04x (%s), type: %s, value: %ld",
           ENUM_NAME(type),
           endpoint_id,
           endpoint_name(endpoint_id),
           cluster_id,
           cluster_name(cluster_id),
           attribute_id,
           attribute_name(cluster_id, attribute_id),
           ENUM_NAME(val->type),
           int_val);

  if (type == PRE_UPDATE)
  {
    // PRE_UPDATE means the attribute is about to be updated in the Matter SDK's database.
    // No validity check has been performed yet, so value may be invalid.
    // For example, we WILL get here if the update is to turn on the light, regardless of its current state.

    if (endpoint_id == light_endpoint_id || endpoint_id == lock_endpoint_id)
    {
      // Handle light and lock even if the value is same as current state, just in case
      // we have got out-of-sync with the actual state.
      return app_driver_attribute_update(endpoint_id, cluster_id, attribute_id, val);
    }

    if (endpoint_id == closure_endpoint_id)
    {
      // Handle closure, dimension
      return app_driver_attribute_update(endpoint_id, cluster_id, attribute_id, val);
    }
  }
  else if (type == POST_UPDATE)
  {
    // POST_UPDATE means the attribute has been updated successfully in the Matter SDK's database.
    // We will only get here if attribute value is in correct range and an update was made.
    // For example, we will NOT get here if the update is to turn on the light, and the light was already on.

    if (endpoint_id == occupancy_endpoint_id)
    {
      // Handle occupancy endpoint specific attributes
      return app_driver_attribute_update(endpoint_id, cluster_id, attribute_id, val);
    }

    if (endpoint_id == dimension_endpoint_id)
    {
      // Handle dimension endpoint specific attributes
      return app_driver_attribute_update(endpoint_id, cluster_id, attribute_id, val);
    }

    if (endpoint_id == mode_select_endpoint_id)
    {
      // Handle mode select endpoint specific attributes
      // ID = 3, Type = 8, Value = 0 (normal), 1 (reboot) or 2 (calibrate)

      if (int_val != read_nvs_int(cfg_doorProtocol))
      {
        ESP_LOGI(TAG,
                 "Mode select attribute changed to %d (%s)",
                 int_val,
                 gdo_protocol_type_to_string(static_cast<gdo_protocol_type_t>(int_val)));
        write_nvs_int(cfg_doorProtocol, int_val);
        app_driver_gdo_comms_shutdown();
        app_driver_gdo_comms_init();
      }
      /*
      if (int_val == (uint32_t)GdoMode::Reboot)
      {
        ESP_LOGI(TAG, "Mode select attribute triggered reboot (1 second delay)");
        schedule_reboot();
        matter_set_mode((uint8_t)GdoMode::Normal); // return to normal
      }
      else if (int_val == (uint32_t)GdoMode::Calibrate || int_val == (uint32_t)GdoMode::CalibrateAuto)
      {
        // Using mode_select to trigger calibration as current clients (like Home Assistant) do not have a dedicated calibration
      command yet
        // TODO: Remove/replace with a dedicated calibration command when available
        bool automatic = (int_val == (uint32_t)GdoMode::CalibrateAuto);
        ESP_LOGI(TAG, "Mode select attribute triggered %s calibration", automatic ? "automatic" : "simple");
        esp_err_t err = matter_start_calibration(automatic);
        matter_set_mode((uint8_t)GdoMode::Normal); // return to normal so calibrate can be selected again
        return err;
      }
        */
      return ESP_OK;
    }
  }

  return ESP_OK;
}

/****************************************************************************
 * Matter event callback
 *
 */
static void matter_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
  switch (event->Type)
  {
  case chip::DeviceLayer::DeviceEventType::kInterfaceIpAddressChanged:
  {
    chip::DeviceLayer::InterfaceIpChangeType changeType = event->InterfaceIpAddressChanged.Type;
    ESP_LOGD(TAG, "Interface IP Address changed: %s", ENUM_NAME(changeType));
    break;
  }

  case chip::DeviceLayer::DeviceEventType::kCommissioningComplete:
    ESP_LOGI(TAG, "Commissioning complete at: %s (%s UTC)", localTimeString(), timeString());
    break;

  case chip::DeviceLayer::DeviceEventType::kFailSafeTimerExpired:
    ESP_LOGE(TAG, "Commissioning failed, fail safe timer expired");
    break;

  case chip::DeviceLayer::DeviceEventType::kCommissioningSessionStarted:
    ESP_LOGI(TAG, "Commissioning session started");
    break;

  case chip::DeviceLayer::DeviceEventType::kCommissioningSessionStopped:
    ESP_LOGI(TAG, "Commissioning session stopped");
    break;

  case chip::DeviceLayer::DeviceEventType::kCommissioningWindowOpened:
    ESP_LOGI(TAG, "Commissioning window opened");
    break;

  case chip::DeviceLayer::DeviceEventType::kCommissioningWindowClosed:
    ESP_LOGI(TAG, "Commissioning window closed");
    break;

  case chip::DeviceLayer::DeviceEventType::kFabricRemoved:
  {
    ESP_LOGI(TAG, "Fabric removed successfully");
    if (chip::Server::GetInstance().GetFabricTable().FabricCount() == 0)
    {
      chip::CommissioningWindowManager &commissionMgr = chip::Server::GetInstance().GetCommissioningWindowManager();
      constexpr auto kTimeoutSeconds = chip::System::Clock::Seconds16(k_timeout_seconds);
      if (!commissionMgr.IsCommissioningWindowOpen())
      {
        /* After removing last fabric, this example does not remove the Wi-Fi
         * credentials and still has IP connectivity so, only advertising on
         * DNS-SD.
         */
        CHIP_ERROR err =
            commissionMgr.OpenBasicCommissioningWindow(kTimeoutSeconds, chip::CommissioningWindowAdvertisement::kDnssdOnly);
        if (err != CHIP_NO_ERROR)
        {
          ESP_LOGE(TAG, "Failed to open commissioning window, err:%" CHIP_ERROR_FORMAT, err.Format());
        }
      }
    }
    break;
  }

  case chip::DeviceLayer::DeviceEventType::kFabricWillBeRemoved:
    ESP_LOGI(TAG, "Fabric will be removed");
    break;

  case chip::DeviceLayer::DeviceEventType::kFabricUpdated:
    ESP_LOGI(TAG, "Fabric is updated");
    break;

  case chip::DeviceLayer::DeviceEventType::kFabricCommitted:
    ESP_LOGI(TAG, "Fabric is committed");
    break;

  case chip::DeviceLayer::DeviceEventType::kBLEDeinitialized:
    ESP_LOGI(TAG, "BLE deinitialized and memory reclaimed");
    break;

  case chip::DeviceLayer::DeviceEventType::kESPSystemEvent:
  {
    const auto &sys = event->Platform.ESPSystemEvent;
    if (sys.Base == IP_EVENT)
    {
      if (sys.Id == IP_EVENT_GOT_IP6)
      {
        esp_ip6_addr_t addr = sys.Data.IpGotIp6.ip6_info.ip;
        const esp_ip6_addr_type_t type = esp_netif_ip6_get_addr_type(&addr);
        ESP_LOGI(TAG, "ESPSystemEvent: IPv6 address: " IPV6STR " type: %s", IPV62STR(addr), ENUM_NAME(type));
        if (type == ESP_IP6_ADDR_IS_UNIQUE_LOCAL || type == ESP_IP6_ADDR_IS_GLOBAL)
        {
          initialize_sntp();
#ifdef CONFIG_GDO_ENABLE_SYSLOG
          start_syslog_discovery();
#endif // CONFIG_GDO_ENABLE_SYSLOG
        }
      }
      else if (sys.Id == IP_EVENT_STA_GOT_IP)
      {
        esp_ip4_addr_t addr = sys.Data.IpGotIp.ip_info.ip;
        ESP_LOGI(TAG, "ESPSystemEvent: IPv4 address: " IPSTR, IP2STR(&addr));
        initialize_sntp();
      }
      else
      {
        ESP_LOGW(TAG, "ESPSystemEvent: Unhandled IP event %s (%ld)", ENUM_CAST_NAME(ip_event_t, sys.Id), sys.Id);
      }
    }
    else if (sys.Base == WIFI_EVENT)
    {
      ESP_LOGD(TAG, "ESPSystemEvent: Wi-Fi event %s (%ld)", ENUM_CAST_NAME(wifi_event_t, sys.Id), sys.Id);
    }
    else
    {
      ESP_LOGW(TAG, "ESPSystemEvent: Unhandled event: base=%s id=%ld", sys.Base, sys.Id);
    }
    break;
  }
  case chip::DeviceLayer::DeviceEventType::kWiFiConnectivityChange:
    ESP_LOGI(TAG,
             "Wi-Fi connectivity change: %s",
             ENUM_CAST_NAME(chip::DeviceLayer::ConnectivityChange, event->WiFiConnectivityChange.Result));
    break;

  case chip::DeviceLayer::DeviceEventType::kInternetConnectivityChange:
  {
    chip::DeviceLayer::ConnectivityChange Ipv4Change = event->InternetConnectivityChange.IPv4;
    chip::DeviceLayer::ConnectivityChange Ipv6Change = event->InternetConnectivityChange.IPv6;
    ESP_LOGD(TAG, "Internet connectivity change event received, IPv4 status: %s", ENUM_NAME(Ipv4Change));
    ESP_LOGD(TAG, "Internet connectivity change event received, IPv6 status: %s", ENUM_NAME(Ipv6Change));
    break;
  }

  case chip::DeviceLayer::DeviceEventType::kDnssdInitialized:
    ESP_LOGI(TAG, "DNS-SD initialized");
    break;

  case chip::DeviceLayer::DeviceEventType::kServerReady:
    ESP_LOGI(TAG, "Server is ready at: %s (%s UTC)", localTimeString(), timeString());
    break;

  case chip::DeviceLayer::DeviceEventType::kServiceConnectivityChange:
    ESP_LOGI(TAG, "Service connectivity change event received");
    break;

  case chip::DeviceLayer::DeviceEventType::kThreadConnectivityChange:
    ESP_LOGI(TAG, "Thread connectivity change event received");
    break;

  case chip::DeviceLayer::DeviceEventType::kTimeSyncChange:
    ESP_LOGI(TAG, "Time synchronization change:%s synchronized", event->TimeSyncChange.IsTimeSynchronized ? "" : " not");
    break;

  case chip::DeviceLayer::DeviceEventType::kSecureSessionEstablished:
    ESP_LOGI(TAG, "Secure session established");
    break;

  case chip::DeviceLayer::DeviceEventType::kFactoryReset:
    ESP_LOGI(TAG, "Factory reset event received");
    // Erase all NVS storage
    erase_nvs_data();
    // Shutdown GDO communications
    app_driver_gdo_comms_shutdown();
    break;

  case chip::DeviceLayer::DeviceEventType::kServiceProvisioningChange:
    ESP_LOGI(TAG, "Service provisioning change event received");
    break;

  case chip::DeviceLayer::DeviceEventType::kThreadStateChange:
  {
    auto &eventData = event->ThreadStateChange;
    ESP_LOGD(TAG,
             "Thread state change event: role: %d, address: %d, net data: %d, child nodes: %d",
             eventData.RoleChanged,
             eventData.AddressChanged,
             eventData.NetDataChanged,
             eventData.ChildNodesChanged);
    break;
  }

  case chip::DeviceLayer::DeviceEventType::kOperationalNetworkEnabled:
    ESP_LOGI(TAG, "Operational network enabled event received");
    break;

  case chip::DeviceLayer::DeviceEventType::kCHIPoBLEConnectionEstablished:
    ESP_LOGI(TAG, "CHIPoBLE connection established event received");
    break;

  case chip::DeviceLayer::DeviceEventType::kCHIPoBLEConnectionClosed:
    ESP_LOGI(TAG, "CHIPoBLE connection closed event received");
    break;

  case chip::DeviceLayer::DeviceEventType::kCHIPoBLEAdvertisingChange:
    ESP_LOGI(TAG, "CHIPoBLE advertising change event received");
    break;

  default:
    ESP_LOGW(TAG, "Unknown callback value: 0x%04X", event->Type);
    break;
  }
}

/****************************************************************************
 * Matter ModeSelect supported nodes manager...
 *
 */
namespace chip {
namespace app {
namespace Clusters {
namespace ModeSelect {

class GdoSupportedModesManager : public SupportedModesManager
{
private:
  using ModeOption = Structs::ModeOptionStruct::Type;

  static const ModeOption *options(size_t &count)
  {
    static ModeOption mode_options[GDO_PROTOCOL_MAX];
    // Special case for automatic Sec+ mode at index 0 (otherwise it is named "Unknown ")
    mode_options[0] = {CharSpan::fromCharString("Automatic"), static_cast<uint8_t>(0), {}};
    for (size_t i = 1; i < GDO_PROTOCOL_MAX; ++i)
    {
      mode_options[i] = {
          CharSpan::fromCharString(gdo_protocol_type_to_string(static_cast<gdo_protocol_type_t>(i))), static_cast<uint8_t>(i), {}};
    }
    count = GDO_PROTOCOL_MAX;
    return mode_options;
  }

public:
  static size_t optionCount()
  {
    size_t count = 0;
    options(count);
    return count;
  }

  ModeOptionsProvider getModeOptionsProvider(EndpointId endpoint_id) const override
  {
    if (endpoint_id != mode_select_endpoint_id)
      return {};

    size_t count = 0;
    const ModeOption *mode_options = options(count);
    return {mode_options, mode_options + count};
  }

  Protocols::InteractionModel::Status getModeOptionByMode(EndpointId endpoint_id, uint8_t mode, const ModeOption **data) const override
  {
    ModeOptionsProvider mode_options = getModeOptionsProvider(endpoint_id);
    for (const ModeOption *option = mode_options.begin(); option != mode_options.end(); ++option)
    {
      if (option->mode == mode)
      {
        *data = option;
        return Protocols::InteractionModel::Status::Success;
      }
    }

    *data = nullptr;
    return Protocols::InteractionModel::Status::InvalidCommand;
  }
};

} // namespace ModeSelect
} // namespace Clusters
} // namespace app
} // namespace chip

static GdoSupportedModesManager mode_select_manager;

/****************************************************************************
 * Device instance info: factory partition values, except a MAC based serial number.
 */
class GdoDeviceInstanceInfoProvider : public chip::DeviceLayer::ESP32FactoryDataProvider
{
public:
  CHIP_ERROR GetSerialNumber(char *buf, size_t bufSize) override
  {
    uint8_t mac[6];
    VerifyOrReturnError(esp_efuse_mac_get_default(mac) == ESP_OK, CHIP_ERROR_INTERNAL);
    int len = snprintf(buf, bufSize, "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_LOGI(TAG, "Serial Number: %s (size %d)", buf, static_cast<int>(bufSize));
    VerifyOrReturnError(len > 0 && static_cast<size_t>(len) < bufSize, CHIP_ERROR_BUFFER_TOO_SMALL);
    return CHIP_NO_ERROR;
  }

  CHIP_ERROR GetProductLabel(char *buf, size_t bufSize) override
  {
    VerifyOrReturnError(buf != nullptr && bufSize > 0, CHIP_ERROR_INVALID_ARGUMENT);

    const char *label = gdo_protocol_type_to_string(static_cast<gdo_protocol_type_t>(read_nvs_int(cfg_doorProtocol)));
    size_t len = std::strlen(label);
    VerifyOrReturnError(len + 1 <= bufSize, CHIP_ERROR_BUFFER_TOO_SMALL);
    ESP_LOGI(TAG, "Product Label: %s (size %d)", label, static_cast<int>(bufSize));
    std::memcpy(buf, label, len + 1);
    return CHIP_NO_ERROR;
  }
};
static GdoDeviceInstanceInfoProvider device_info_provider;

/****************************************************************************
 * Initialization
 *
 */
extern void matter_comms_init()
{
  if (matter_comms_init_done)
    return;

  ESP_LOGI(TAG, "Initializing Matter communications");

  /* Create a Matter node and add the mandatory Root Node device type on
   * endpoint 0 */
  node::config_t node_config;
  strcpy(node_config.root_node.basic_information.node_label, "GDO Prototype");
  // Create the mandatory Root Node device type on endpoint 0.
  node_t *node = node::create(&node_config, app_attribute_update_cb, app_identification_cb);
  ABORT_APP_ON_FAILURE(node != nullptr, ESP_LOGE(TAG, "Failed to create Matter node"));
  endpoint_t *root_node_ep = endpoint::get_first(node);

  // Update the Basic Information cluster on endpoint 0.

  char product_url[] = "https://github.com/dkerr64/matter-gdo";
  char product_label[] = "GDO";
  char serial_number[] = "000000000000";
  // The above values are not actually used... URL and label are set in the factory partition,
  // and serial number is set by the device instance info provider.  But the attributes need to
  // be created here else the cluster will not have the required attributes.
  cluster_t *basic_info_cluster = cluster::get(root_node_ep, chip::app::Clusters::BasicInformation::Id);
  cluster::basic_information::attribute::create_product_url(basic_info_cluster, product_url, strlen(product_url));
  cluster::basic_information::attribute::create_product_label(basic_info_cluster, product_label, strlen(product_label));
  cluster::basic_information::attribute::create_serial_number(basic_info_cluster, serial_number, strlen(serial_number));
  // Basic Information values (product name, URL, label, serial number, manufacturing date)
  // are served by the device instance info provider, not by cluster attributes.
  set_custom_device_instance_info_provider(&device_info_provider);

  ESP_LOGI(TAG, "Basic Information Cluster initialized!");

  cluster::time_synchronization::config_t time_sync_cfg;
  // Create the mandatory cluster delegate required by the Matter specification
  static chip::app::Clusters::TimeSynchronization::DefaultTimeSyncDelegate time_sync_delegate;
  time_sync_cfg.delegate = &time_sync_delegate;
  // Register the cluster on Endpoint 0 as a SERVER
  cluster_t *time_sync_cluster = cluster::time_synchronization::create(root_node_ep, &time_sync_cfg, CLUSTER_FLAG_SERVER);
  // Add the Time Zone feature to allow regional time translations
  cluster::time_synchronization::feature::time_zone::config_t tz_cfg;
  cluster::time_synchronization::feature::time_zone::add(time_sync_cluster, &tz_cfg);
  ESP_LOGI(TAG, "Time Synchronization Cluster initialized!");

  // Add Actions cluster to root endpoint
  cluster_t *actions_cluster = cluster::create(root_node_ep, Actions::Id, CLUSTER_FLAG_SERVER);
  app_matter_actions_cluster_create(actions_cluster);
  ESP_LOGI(TAG, "Actions cluster initialized");

  // ENDPOINT CREATION.
  // The order we create these determine the endpoint IDs assigned to each cluster.  Don't change order as
  // it may affect clients (in particular if anyone created scripts with chip-tool)

  // #1 Create a Closure Control endpoint
  closure::config_t closure_config = {};
  closure_config.closure_control.feature_flags =
      cluster::closure_control::feature::positioning::get_id() | cluster::closure_control::feature::calibration::get_id();
  endpoint_t *closure_endpoint = closure::create(node, &closure_config, ENDPOINT_FLAG_NONE, nullptr);
  closure_endpoint_id = endpoint::get_id(closure_endpoint);
  closure_set_control_delegate(closure_endpoint_id);
  ESP_LOGI(TAG, "Closure created with endpoint_id %d", closure_endpoint_id);

  // #2 Create a Closure Dimension endpoint (child of Closure Control)
  closure_panel::config_t closure_dimension = {};
  closure_dimension.closure_dimension.feature_flags =
      cluster::closure_dimension::feature::positioning::get_id() | cluster::closure_dimension::feature::translation::get_id();
  endpoint_t *dimension_endpoint = closure_panel::create(node, &closure_dimension, ENDPOINT_FLAG_NONE, nullptr);
  dimension_endpoint_id = endpoint::get_id(dimension_endpoint);
  // 2500 represents 25%, this means we will set door to 1/4 steps between open
  // and closed (after calibration)
  esp_matter_attr_val_t resolution = esp_matter_uint16(2500);
  // A request for a single step will move the door 25%
  esp_matter_attr_val_t step_value = esp_matter_uint16(2500);
  attribute::set_val(dimension_endpoint_id, ClosureDimension::Id, ClosureDimension::Attributes::Resolution::Id, &resolution);
  attribute::set_val(dimension_endpoint_id, ClosureDimension::Id, ClosureDimension::Attributes::StepValue::Id, &step_value);
  closure_set_dimension_delegate(dimension_endpoint_id);
  ESP_LOGI(TAG, "Closure dimension created with endpoint_id %d", dimension_endpoint_id);

  // #3 Create a Light endpoint
  on_off_light::config_t light_config = {};
  light_config.on_off.on_off = false;
  endpoint_t *light_endpoint = on_off_light::create(node, &light_config, ENDPOINT_FLAG_NONE, nullptr);
  light_endpoint_id = endpoint::get_id(light_endpoint);
  ESP_LOGI(TAG, "Light created with endpoint_id %d", light_endpoint_id);

  // #4 Create a Door Lock endpoint, this actually enables/disables the GDO remote
  door_lock::config_t lock_config = {};
  lock_config.door_lock.lock_state = chip::to_underlying(DoorLock::DlLockState::kUnlocked);
  lock_config.door_lock.lock_type = chip::to_underlying(DoorLock::DlLockType::kOther);
  // lock_config.door_lock.delegate = &chip::app::Clusters::lock_delegate;
  endpoint_t *lock_endpoint = door_lock::create(node, &lock_config, ENDPOINT_FLAG_NONE, nullptr);
  cluster::door_lock::attribute::create_auto_relock_time(cluster::get(lock_endpoint, DoorLock::Id), 0);
  lock_endpoint_id = endpoint::get_id(lock_endpoint);
  ESP_LOGI(TAG, "Lock created with endpoint_id %d", lock_endpoint_id);

  // #5 Create an occupancy sensor endpoint (which covers motion)
  occupancy_sensor::config_t occupancy_config = {};
  // Assuming passive infrared for now.  On Sec+1.0 doors we may not have that, it may be based on
  // an object crossing the obstruction sensor (either kOccupancyEvent or kOther?)
  occupancy_config.occupancy_sensing.feature_flags = chip::to_underlying(OccupancySensing::Feature::kPassiveInfrared);
  // Keep deprecated sensor type bitmap set too, for clients that don't yet read the Feature flags.
  occupancy_config.occupancy_sensing.occupancy_sensor_type = chip::to_underlying(OccupancySensing::OccupancySensorTypeEnum::kPir);
  occupancy_config.occupancy_sensing.occupancy_sensor_type_bitmap =
      chip::to_underlying(OccupancySensing::OccupancySensorTypeBitmap::kPir);
  endpoint_t *occupancy_endpoint = occupancy_sensor::create(node, &occupancy_config, ENDPOINT_FLAG_NONE, nullptr);
  occupancy_endpoint_id = endpoint::get_id(occupancy_endpoint);
  cluster_t *cluster = cluster::get(occupancy_endpoint, OccupancySensing::Id);

  cluster::occupancy_sensing::attribute::create_hold_time(cluster, 3);
  // We should pass in a TLV-encoded structure for the hold time limits instead of nullptr, 0, 0. But under the covers that is
  // not supported yet, so we pass nullptr, 0, 0 for now.  The ESP-Matter SDK sets Min/Max/Defaults to 1, 300 and 30 seconds
  // respectively. We can change these after the matter server has started and the cluster instance is available (see below)
  cluster::occupancy_sensing::attribute::create_hold_time_limits(cluster, nullptr, 0, 0);
  ESP_LOGI(TAG, "Occupancy sensor created with endpoint_id %d", occupancy_endpoint_id);

  // #6 Create a mode select endpoint
  mode_select::config_t mode_select_config = {};
  mode_select_config.mode_select.delegate = &mode_select_manager;
  endpoint_t *mode_select_endpoint = mode_select::create(node, &mode_select_config, ENDPOINT_FLAG_DESTROYABLE, NULL);
  mode_select_endpoint_id = endpoint::get_id(mode_select_endpoint);

  // Set the parent/child relationship for all the endpoints
  endpoint::set_parent_endpoint(dimension_endpoint, closure_endpoint);
  endpoint::set_parent_endpoint(light_endpoint, closure_endpoint);
  endpoint::set_parent_endpoint(lock_endpoint, closure_endpoint);
  endpoint::set_parent_endpoint(occupancy_endpoint, closure_endpoint);
  endpoint::set_parent_endpoint(mode_select_endpoint, closure_endpoint);
  ESP_LOGI(TAG, "Endpoint parent/child relationships set");

  /* Matter start */
  esp_matter::start(matter_event_cb);

#ifdef CONFIG_ENABLE_BG_EVENT_PROCESSING
  chip::DeviceLayer::PlatformMgr().StartBackgroundEventLoopTask();
#endif // CONFIG_ENABLE_BG_EVENT_PROCESSING

  // After starting Matter, we can read the initial (non-volatile) values of attributes and update the driver accordingly.
  esp_matter_attr_val_t val;
  attribute::get_val(occupancy_endpoint_id, OccupancySensing::Id, OccupancySensing::Attributes::HoldTime::Id, &val);
  app_driver_attribute_update(occupancy_endpoint_id, OccupancySensing::Id, OccupancySensing::Attributes::HoldTime::Id, &val);

  // Now find and save the clusters created for each endpoint
  control_cluster = ClosureControl::GetClusterInstance(closure_endpoint_id);
  // dimension_cluster = ClosureDimension::GetClusterInstance(dimension_endpoint_id);
  auto &registry = esp_matter::data_model::provider::get_instance().registry();
  dimension_cluster = static_cast<ClosureDimension::ClosureDimensionCluster *>(
      registry.Get(ConcreteClusterPath(dimension_endpoint_id, ClosureDimension::Id)));
  occupancy_cluster = OccupancySensing::FindClusterOnEndpoint(occupancy_endpoint_id);

  {
    // The occupancy sensing cluster instance exists only once the endpoint is enabled by start(), the ESP-Matter SDK
    // sets default values for the hold time limits min/max/default to 1, 300 and 30 seconds respectively.
    chip::DeviceLayer::StackLock lock;
    OccupancySensing::Structs::HoldTimeLimitsStruct::Type hold_time_limits;
    hold_time_limits.holdTimeMin = 1;
    hold_time_limits.holdTimeMax = 10;
    hold_time_limits.holdTimeDefault = 3;
    occupancy_cluster->SetHoldTimeLimits(hold_time_limits);
  }

  ESP_LOGI(TAG, "Matter comms initialization complete");
  matter_comms_init_done = true;

#if CONFIG_ENABLE_CHIP_SHELL
  esp_matter::console::diagnostics_register_commands();
  esp_matter::console::wifi_register_commands();
  esp_matter::console::factoryreset_register_commands();
  esp_matter::console::attribute_register_commands();
#if CONFIG_OPENTHREAD_CLI
  esp_matter::console::otcli_register_commands();
#endif
  esp_matter::console::init();
#endif
}

extern void matter_comms_shutdown()
{
  if (!matter_comms_init_done)
    return;

  ESP_LOGI(TAG, "Shutting down Matter communications");
  matter_comms_init_done = false;
}

/****************************************************************************
 * Helper functions
 *
 */
esp_err_t matter_set_mode(uint8_t mode)
{
  if (mode >= GdoSupportedModesManager::optionCount()) // mode values are the array indices
    return ESP_ERR_INVALID_ARG;

  esp_matter_attr_val_t value = esp_matter_uint8(mode);

  return attribute::set_val(mode_select_endpoint_id, ModeSelect::Id, ModeSelect::Attributes::CurrentMode::Id, &value);
}

uint8_t matter_get_mode(void)
{
  esp_matter_attr_val_t value = esp_matter_invalid(NULL);
  esp_err_t err = attribute::get_val(mode_select_endpoint_id, ModeSelect::Id, ModeSelect::Attributes::CurrentMode::Id, &value);
  if (err == ESP_OK && value.type == ESP_MATTER_VAL_TYPE_UINT8)
  {
    return value.val.u8;
  }
  return 0;
}

esp_err_t matter_notify_product_label_change(const char *product_label)
{
  if (!matter_comms_init_done)
    return ESP_OK;

  // Acquire the CHIP stack lock when calling from outside the Matter event loop task
  esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
  ConcreteAttributePath path(0, BasicInformation::Id, BasicInformation::Attributes::ProductLabel::Id);
  MatterReportingAttributeChangeCallback(path);
  return ESP_OK;
}
