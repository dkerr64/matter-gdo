/****************************************************************************
 *
 * Copyright (c) 2023-26 David A Kerr... https://github.com/dkerr64/
 * All Rights Reserved.
 * Licensed under terms of the GPL-3.0 License.
 *
 */
#define LOG_LOCAL_LEVEL ESP_LOG_VERBOSE

// System build includes
#include <sdkconfig.h>

// C/C++ language includes
#include <algorithm>

// ESP-IDF include files...
#include <esp_netif.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <lwip/sockets.h>

#if defined(CONFIG_GDO_ENABLE_SYSLOG) && defined(CONFIG_OPENTHREAD_DNS_CLIENT)
#include <esp_openthread.h>
#include <esp_openthread_lock.h>
#include <openthread/dns_client.h>
#include <openthread/error.h>
#endif

#include <lib/support/logging/CHIPLogging.h>

// Our project include files...
#include "app_config.h"
#include "app_log.h"
#include "app_utils.h"

static constexpr char *TAG = "app_log";
bool app_log_init_done = false;
vprintf_like_t old_vprintf = nullptr;

#define LOG_BUFFER_SIZE (1024 * 16)
#define LINE_BUFFER_SIZE 512

typedef struct logBuffer
{
  uint32_t wrapped;
  uint32_t head;
  uint32_t tail;                                                                // points to the start of valid data in the buffer
  char buffer[LOG_BUFFER_SIZE - sizeof(wrapped) - sizeof(head) - sizeof(tail)]; // sized so whole struct is LOG_BUFFER_SIZE bytes
} logBuffer;
static logBuffer *msgBuffer = NULL; // Circular buffer to save log messages as they occur
static char *lineBuffer = NULL;     // Buffer to hold a single line of log message
static SemaphoreHandle_t logMutex = NULL;

#ifdef CONFIG_GDO_ENABLE_SYSLOG
typedef struct syslogServer
{
  uint16_t port;
  esp_ip6_addr_t IPv6;
} syslogServer;
static syslogServer syslogSrv = {};
char nvs_key_syslogSrv[] = "syslogSrv6";
static bool syslogDiscovered = false;
static bool syslogEnabledFlag = false;
TaskHandle_t syslogTask = NULL;

static esp_netif_t *get_syslog_netif()
{
  esp_netif_t *netif = esp_netif_get_handle_from_ifkey("OT_DEF");
  if (!netif)
    netif = esp_netif_get_default_netif();
  return netif;
}

/****************************************************************************
 *
 * We are rolling our own mDNS query to find a syslog service on the local network.
 * This is necessary because including the ESP mDNS library causes the firmware size
 * to exceed available flash memory.
 *
 */
static constexpr uint16_t kMdnsPort = 5353;
static constexpr const char *kMdnsLinkLocalAddr = "ff02::fb";
static constexpr int kQueryTimeoutMs = 3000;
static constexpr size_t kMaxRecords = 8;
static constexpr uint16_t kDnsTypePtr = 12;
static constexpr uint16_t kDnsTypeAaaa = 28;
static constexpr uint16_t kDnsTypeSrv = 33;

struct SrvRecord
{
  char owner[128];
  char target[128];
  uint16_t port;
};

struct AaaaRecord
{
  char name[128];
  esp_ip6_addr_t addr;
};

#if defined(CONFIG_OPENTHREAD_DNS_CLIENT)
struct ThreadDnsResult
{
  TaskHandle_t task;
  otError error;
  char instances[kMaxRecords][64];
  size_t count;
  syslogServer server;
};

static void thread_dns_browse_callback(otError error, const otDnsBrowseResponse *response, void *context)
{
  auto *result = static_cast<ThreadDnsResult *>(context);
  result->error = error;
  if (error == OT_ERROR_NONE)
  {
    for (uint16_t i = 0; i < kMaxRecords; i++)
    {
      error = otDnsBrowseResponseGetServiceInstance(response, i, result->instances[i], sizeof(result->instances[i]));
      if (error == OT_ERROR_NOT_FOUND)
        break;
      if (error != OT_ERROR_NONE)
      {
        result->error = error;
        break;
      }
      result->count++;
    }
  }
  xTaskNotifyGive(result->task);
}

static void thread_dns_resolve_callback(otError error, const otDnsServiceResponse *response, void *context)
{
  auto *result = static_cast<ThreadDnsResult *>(context);
  if (error == OT_ERROR_NONE)
  {
    otDnsServiceInfo info = {};
    error = otDnsServiceResponseGetServiceInfo(response, &info);
    if (error == OT_ERROR_NONE)
    {
      if (info.mPort == 0 || otIp6IsAddressUnspecified(&info.mHostAddress))
        error = OT_ERROR_NOT_FOUND;
      else
      {
        result->server = {};
        result->server.port = info.mPort;
        memcpy(result->server.IPv6.addr, info.mHostAddress.mFields.m8, sizeof(result->server.IPv6.addr));
      }
    }
  }
  result->error = error;
  xTaskNotifyGive(result->task);
}

static void find_thread_service(const char *service_name, const char *proto)
{
  char query_name[128];
  int written = snprintf(query_name, sizeof(query_name), "%s.%s.default.service.arpa.", service_name, proto);
  if (written < 0 || static_cast<size_t>(written) >= sizeof(query_name))
  {
    ESP_LOGW(TAG, "Thread DNS-SD service name is too long");
    return;
  }

  ThreadDnsResult result = {};
  result.task = xTaskGetCurrentTaskHandle();
  if (!esp_openthread_lock_acquire(portMAX_DELAY))
  {
    ESP_LOGW(TAG, "Failed to acquire Thread lock for DNS-SD");
    return;
  }
  otInstance *instance = esp_openthread_get_instance();
  otError error =
      instance ? otDnsClientBrowse(instance, query_name, thread_dns_browse_callback, &result, nullptr) : OT_ERROR_INVALID_STATE;
  esp_openthread_lock_release();
  if (error != OT_ERROR_NONE)
  {
    ESP_LOGW(TAG, "Failed to start Thread DNS-SD browse: %s", otThreadErrorToString(error));
    return;
  }
  ESP_LOGD(TAG, "Browsing %s through Thread DNS-SD", query_name);
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  if (result.error != OT_ERROR_NONE)
  {
    ESP_LOGW(TAG, "Thread DNS-SD browse failed: %s", otThreadErrorToString(result.error));
    return;
  }
  ESP_LOGD(TAG, "Thread DNS-SD returned %u service instances", result.count);
  if (result.count == 0)
    ESP_LOGW(TAG, "No syslog instances in Thread DNS-SD response; check the border router discovery proxy");

  for (size_t i = 0; i < result.count; i++)
  {
    ESP_LOGD(TAG, "Resolving Thread DNS-SD instance: %s", result.instances[i]);
    if (!esp_openthread_lock_acquire(portMAX_DELAY))
    {
      ESP_LOGW(TAG, "Failed to acquire Thread lock for DNS-SD resolve");
      return;
    }
    error = otDnsClientResolveServiceAndHostAddress(
        instance, result.instances[i], query_name, thread_dns_resolve_callback, &result, nullptr);
    esp_openthread_lock_release();
    if (error != OT_ERROR_NONE)
    {
      ESP_LOGW(TAG, "Failed to start Thread DNS-SD resolve: %s", otThreadErrorToString(error));
      continue;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (result.error != OT_ERROR_NONE)
    {
      ESP_LOGW(TAG, "Thread DNS-SD resolve failed for %s: %s", result.instances[i], otThreadErrorToString(result.error));
      continue;
    }

    char address[INET6_ADDRSTRLEN] = {};
    inet_ntop(AF_INET6, result.server.IPv6.addr, address, sizeof(address));
    ESP_LOGI(TAG, "Found syslog server %s: [%s]:%u", result.instances[i], address, result.server.port);
    syslogSrv = result.server;
    syslogDiscovered = true;
    if (!write_nvs_data(nvs_key_syslogSrv, &syslogSrv, sizeof(syslogSrv)))
      ESP_LOGW(TAG, "Failed to cache syslog server");
    return;
  }
}
#endif

// Encode a dotted name (e.g. "_syslog._udp.local") into DNS wire format.
size_t encode_name(const char *name, uint8_t *out, size_t out_size)
{
  size_t pos = 0;
  const char *label = name;
  while (*label)
  {
    const char *dot = strchr(label, '.');
    size_t len = dot ? (size_t)(dot - label) : strlen(label);
    if (len > 63 || pos + len + 1 >= out_size)
      return 0;
    out[pos++] = (uint8_t)len;
    memcpy(&out[pos], label, len);
    pos += len;
    label += len;
    if (dot)
      label++;
    else
      break;
  }
  if (pos + 1 >= out_size)
    return 0;
  out[pos++] = 0;
  return pos;
}

// Decode a (possibly compressed) DNS name at offset. Returns bytes consumed
// from offset (following compression pointers transparently), or 0 on error.
size_t decode_name(const uint8_t *msg, size_t msg_len, size_t offset, char *out, size_t out_size)
{
  size_t pos = offset;
  size_t out_pos = 0;
  size_t consumed = 0;
  bool jumped = false;
  int jumps = 0;

  while (pos < msg_len)
  {
    uint8_t len = msg[pos];
    if ((len & 0xC0) == 0xC0)
    {
      if (pos + 1 >= msg_len || ++jumps > 10)
        return 0;
      size_t ptr = ((len & 0x3F) << 8) | msg[pos + 1];
      if (!jumped)
        consumed = pos + 2 - offset;
      jumped = true;
      pos = ptr;
      continue;
    }
    if (len == 0)
    {
      pos++;
      if (!jumped)
        consumed = pos - offset;
      break;
    }
    if (pos + 1 + len >= msg_len || out_pos + len + 1 >= out_size)
      return 0;
    if (out_pos)
      out[out_pos++] = '.';
    memcpy(&out[out_pos], &msg[pos + 1], len);
    out_pos += len;
    pos += len + 1;
  }
  out[out_pos] = '\0';
  return consumed;
}

// Parse one mDNS response packet, looking for a PTR answer for want_service and
// its matching SRV/AAAA records, logging whatever is found.
void parse_mdns_response(const uint8_t *msg, size_t len, const char *want_service)
{
  if (len < 12)
    return;

  uint16_t qdcount = (msg[4] << 8) | msg[5];
  uint16_t ancount = (msg[6] << 8) | msg[7];
  uint16_t nscount = (msg[8] << 8) | msg[9];
  uint16_t arcount = (msg[10] << 8) | msg[11];
  ESP_LOGD(TAG, "Parsing mDNS response: %u bytes, answers=%u authority=%u additional=%u", len, ancount, nscount, arcount);

  size_t pos = 12;
  // Static: these buffers are too large for the discovery task's stack, and
  // this function only ever runs from that single task, so reuse is safe.
  static char name[256];
  static char ptr_target[256];
  static SrvRecord srv[kMaxRecords];
  static AaaaRecord aaaa_rec[kMaxRecords];
  ptr_target[0] = '\0';
  size_t srv_count = 0;
  size_t a_count = 0;

  // Skip the question section.
  for (int i = 0; i < qdcount && pos < len; i++)
  {
    size_t n = decode_name(msg, len, pos, name, sizeof(name));
    if (!n)
      return;
    pos += n + 4; // qtype + qclass
  }

  int total_rr = ancount + nscount + arcount;
  for (int i = 0; i < total_rr && pos < len; i++)
  {
    size_t n = decode_name(msg, len, pos, name, sizeof(name));
    if (!n)
      return;
    pos += n;
    if (pos + 10 > len)
      return;

    uint16_t type = (msg[pos] << 8) | msg[pos + 1];
    pos += 2 + 2 + 4; // skip class and ttl
    uint16_t rdlen = (msg[pos] << 8) | msg[pos + 1];
    pos += 2;
    if (pos + rdlen > len)
      return;
    size_t rdata_offset = pos;

    if (type == kDnsTypePtr && ptr_target[0] == '\0')
    {
      decode_name(msg, len, rdata_offset, ptr_target, sizeof(ptr_target));
    }
    else if (type == kDnsTypeSrv && srv_count < kMaxRecords && rdlen >= 6)
    {
      uint16_t port = (msg[rdata_offset + 4] << 8) | msg[rdata_offset + 5];
      static char target[128];
      if (decode_name(msg, len, rdata_offset + 6, target, sizeof(target)))
      {
        strncpy(srv[srv_count].owner, name, sizeof(srv[srv_count].owner) - 1);
        strncpy(srv[srv_count].target, target, sizeof(srv[srv_count].target) - 1);
        srv[srv_count].port = port;
        srv_count++;
      }
    }
    else if (type == kDnsTypeAaaa && rdlen == sizeof(aaaa_rec[a_count].addr.addr) && a_count < kMaxRecords)
    {
      aaaa_rec[a_count].addr = {};
      memcpy(aaaa_rec[a_count].addr.addr, &msg[rdata_offset], sizeof(aaaa_rec[a_count].addr.addr));
      strncpy(aaaa_rec[a_count].name, name, sizeof(aaaa_rec[a_count].name) - 1);
      a_count++;
    }
    pos = rdata_offset + rdlen;
  }

  if (ptr_target[0] == '\0')
  {
    ESP_LOGI(TAG, "No PTR answer found for %s", want_service);
    return;
  }

  ESP_LOGD(TAG, "mDNS records decoded: PTR=%s SRV=%u AAAA=%u", ptr_target, srv_count, a_count);
  ESP_LOGI(TAG, "Found service instance: %s", ptr_target);
  for (size_t i = 0; i < srv_count; i++)
  {
    if (strcmp(srv[i].owner, ptr_target) != 0)
      continue;
    ESP_LOGI(TAG, "  Host: %s  Port: %u", srv[i].target, srv[i].port);
    for (size_t j = 0; j < a_count; j++)
    {
      if (strcmp(aaaa_rec[j].name, srv[i].target) != 0)
        continue;
      char address[INET6_ADDRSTRLEN] = {};
      inet6_ntoa_r(*(const ip6_addr_t *)&aaaa_rec[j].addr, address, sizeof(address));
      ESP_LOGI(TAG, "    IPv6: %s", address);
      syslogSrv.IPv6 = aaaa_rec[j].addr;
      syslogSrv.port = srv[i].port;
      syslogDiscovered = true;
      write_nvs_data(nvs_key_syslogSrv, &syslogSrv, sizeof(syslogSrv));
      break;
    }
  }
}

// Sends a one-shot mDNS PTR query (e.g. service_name="_syslog", proto="_udp") over a raw
// multicast UDP socket and logs any matching instance/host/port/address found in replies.
// This avoids linking the full ESP-IDF mdns component, which is intentionally excluded from
// this build (CONFIG_USE_MINIMAL_MDNS) to keep image size within the OTA partition budget.
void find_mdns_service(const char *service_name, const char *proto)
{
  char query_name[128];
  snprintf(query_name, sizeof(query_name), "%s.%s.local", service_name, proto);

  esp_netif_t *netif = get_syslog_netif();
  if (!netif)
  {
    ESP_LOGW(TAG, "No network interface is available for IPv6 mDNS");
    return;
  }
  if (netif == esp_netif_get_handle_from_ifkey("OT_DEF"))
  {
#if defined(CONFIG_OPENTHREAD_DNS_CLIENT)
    find_thread_service(service_name, proto);
#else
    ESP_LOGW(TAG, "Thread DNS-SD discovery requires CONFIG_OPENTHREAD_DNS_CLIENT");
#endif
    return;
  }
  ESP_LOGI(TAG, "Querying PTR record for: %s", query_name);
  int if_index = esp_netif_get_netif_impl_index(netif);
  if (if_index <= 0)
  {
    ESP_LOGW(TAG, "Failed to get network interface index for IPv6 mDNS");
    return;
  }
  ESP_LOGD(TAG, "Using network interface index %d for IPv6 mDNS", if_index);
  const char *mdns_addr = kMdnsLinkLocalAddr;
  ESP_LOGD(TAG, "Using link-local mDNS multicast address %s", mdns_addr);

  int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0)
  {
    ESP_LOGW(TAG, "Failed to create socket (errno %d)", errno);
    return;
  }
  ESP_LOGD(TAG, "Created IPv6 mDNS socket %d", sock);

  if (setsockopt(sock, IPPROTO_IPV6, IPV6_MULTICAST_IF, &if_index, sizeof(if_index)) < 0)
  {
    ESP_LOGW(TAG, "Failed to select mDNS multicast interface (errno %d)", errno);
    close(sock);
    return;
  }

  struct sockaddr_in6 local_addr = {};
  local_addr.sin6_family = AF_INET6;
  if (bind(sock, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0)
  {
    ESP_LOGW(TAG, "Failed to bind socket (errno %d)", errno);
    close(sock);
    return;
  }
  ESP_LOGD(TAG, "Bound IPv6 mDNS socket %d to an ephemeral port", sock);

  // Build and send the PTR query packet.
  uint8_t packet[256] = {0};
  // Queries from an ephemeral port request a legacy unicast response.
  uint16_t query_id = static_cast<uint16_t>(esp_random());
  if (query_id == 0)
    query_id = 1;
  packet[0] = query_id >> 8;
  packet[1] = query_id & 0xff;
  packet[5] = 1;
  size_t name_len = encode_name(query_name, &packet[12], sizeof(packet) - 12);
  if (!name_len)
  {
    ESP_LOGW(TAG, "Query name too long: %s", query_name);
    close(sock);
    return;
  }
  size_t pos = 12 + name_len;
  packet[pos++] = 0x00;
  packet[pos++] = kDnsTypePtr; // QTYPE = PTR
  packet[pos++] = 0x00;
  packet[pos++] = 0x01; // QCLASS = IN

  struct sockaddr_in6 dest_addr = {};
  dest_addr.sin6_family = AF_INET6;
  dest_addr.sin6_port = htons(kMdnsPort);
  inet6_aton(mdns_addr, &dest_addr.sin6_addr);
  dest_addr.sin6_scope_id = if_index;
  if (sendto(sock, packet, pos, 0, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) < 0)
  {
    ESP_LOGW(TAG, "Failed to send query (errno %d)", errno);
    close(sock);
    return;
  }
  ESP_LOGD(TAG, "Sent mDNS PTR query for %s (%u bytes)", query_name, pos);

  // Collect replies until the timeout expires.
  uint8_t rx_buf[512];
  _millis_t start = _millis();
  bool found_any = false;
  while (true)
  {
    _millis_t elapsed = _millis() - start;
    if (elapsed >= (_millis_t)kQueryTimeoutMs)
      break;

    struct timeval tv = {};
    int remaining_ms = kQueryTimeoutMs - (int)elapsed;
    tv.tv_sec = remaining_ms / 1000;
    tv.tv_usec = (remaining_ms % 1000) * 1000;

    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(sock, &read_fds);
    int sel = select(sock + 1, &read_fds, NULL, NULL, &tv);
    if (sel <= 0)
      break;

    int n = recv(sock, rx_buf, sizeof(rx_buf), 0);
    if (n <= 0)
      continue;
    if (n < 12 || !(rx_buf[2] & 0x80))
    {
      ESP_LOGD(TAG, "Ignoring mDNS query or short packet (%d bytes)", n);
      continue;
    }
    if (((rx_buf[0] << 8) | rx_buf[1]) != query_id)
    {
      ESP_LOGD(TAG, "Ignoring mDNS response with a different query ID");
      continue;
    }

    found_any = true;
    ESP_LOGD(TAG, "Received mDNS response (%d bytes)", n);
    parse_mdns_response(rx_buf, (size_t)n, query_name);
  }

  if (!found_any)
  {
    ESP_LOGI(TAG, "No services found for %s", query_name);
  }
  else
  {
    ESP_LOGD(TAG, "Finished mDNS query for %s", query_name);
  }

  close(sock);
}

static bool syslogDiscoveryStarted = false;

void syslog_discovery_task(void *arg)
{
  constexpr int kSyslogDiscoveryIntervalMs = 10000;         // retry every 10 seconds until a syslog server is found
  constexpr int kSyslogDiscoveryTimeoutMs = 10 * 60 * 1000; // Abort if not found within 10 minutes
  syslogDiscovered = false;
  ESP_LOGI(TAG, "Starting syslog discovery task");

  // Attempt to read the syslog server information from NVS.
  if (!read_nvs_data(nvs_key_syslogSrv, &syslogSrv, sizeof(syslogSrv)))
  {
    ESP_LOGI(TAG, "No syslog server info in NVS");
    syslogSrv.port = 0;
  }
  else
  {
    ESP_LOGI(TAG, "Syslog server info read from NVS");
    char address[INET6_ADDRSTRLEN] = {};
    inet6_ntoa_r(*(const ip6_addr_t *)&syslogSrv.IPv6, address, sizeof(address));
    ESP_LOGI(TAG, "    IPv6: %s", address);
    ESP_LOGI(TAG, "    Port: %u", syslogSrv.port);
  }

  _millis_t start = _millis();
  while (!syslogDiscovered)
  {
    ESP_LOGD(TAG, "Attempting syslog mDNS discovery");
    find_mdns_service("_syslog", "_udp");
    if (syslogDiscovered)
      break;
    if (_millis() - start >= (_millis_t)kSyslogDiscoveryTimeoutMs)
      break;
    ESP_LOGD(TAG, "Syslog server not found; retrying in %d ms", kSyslogDiscoveryIntervalMs);
    vTaskDelay(pdMS_TO_TICKS(kSyslogDiscoveryIntervalMs));
  }
  if (syslogDiscovered)
  {
    ESP_LOGI(TAG, "Syslog discovery task exiting, server found (stack high water mark: %u bytes)", uxTaskGetStackHighWaterMark(NULL));
  }
  else
  {
    ESP_LOGW(
        TAG, "Syslog discovery task exiting, server not found (stack high water mark: %u bytes)", uxTaskGetStackHighWaterMark(NULL));
    syslogDiscoveryStarted = false;
  }
  vTaskDelete(NULL);
}

// Runs find_mdns_service() on a background task
void start_syslog_discovery()
{
  if (syslogDiscoveryStarted || !syslogEnabledFlag)
    return;

  syslogDiscoveryStarted = true;
  // find_mdns_service()/parse_mdns_response() use sizeable buffers, hence the large stack.
  xTaskCreate(syslog_discovery_task, "syslog_disc", 8192, NULL, tskIDLE_PRIORITY + 1, NULL);
}

#endif

#ifdef CONFIG_GDO_ENABLE_SYSLOG
/****************************************************************************
 *
 * We hook the loging functions so we can keep a rolling buffer of log messages
 * and forward them to a syslog server.
 *
 */

#define SYSLOG_EMERGENCY 0
#define SYSLOG_ALERT 1
#define SYSLOG_CRIT 2
#define SYSLOG_ERROR 3
#define SYSLOG_WARN 4
#define SYSLOG_NOTICE 5
#define SYSLOG_INFO 6
#define SYSLOG_DEBUG 7
#define SYSLOG_NIL "-"
#define SYSLOG_BOM "\xEF\xBB\xBF"

void syslog_send(char *message, size_t msgLen)
{
#if defined(CONFIG_ENABLE_WIFI_STATION) && !defined(CONFIG_ENABLE_MATTER_OVER_THREAD)
  constexpr int kSendIntervalMs = 10;
#else
  // Thread networks are much slower, so throttle syslog sends to avoid overloading the network.
  constexpr int kSendIntervalMs = 50;
#endif
  constexpr int kBufferBackoffMs = 500;
  static int syslog_sock = -1;

  if (!syslogEnabledFlag || syslogSrv.port == 0)
    return;

  if (syslog_sock < 0)
  {
    syslog_sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (syslog_sock < 0)
    {
      esp_rom_printf("%s: Failed to create syslog socket\n", TAG);
      return;
    }
    int flags = fcntl(syslog_sock, F_GETFL, 0);
    fcntl(syslog_sock, F_SETFL, flags | O_NONBLOCK);
  }

  // Syslog messages must not include a trailing newline.
  while (msgLen > 0 && (message[msgLen - 1] == '\n' || message[msgLen - 1] == '\r'))
    message[--msgLen] = '\0';
  if (msgLen == 0)
    return;

  // RFC 3164 PRI: facility local0 (16), severity derived from the log level letter.
  uint8_t syslogPri = 16 * 8;
  if (*message == '>' || *message == 'I')
    syslogPri += SYSLOG_INFO;
  else if (*message == '!' || *message == 'E')
    syslogPri += SYSLOG_ERROR;
  else if (*message == 'W')
    syslogPri += SYSLOG_WARN;
  else if (*message == 'D' || *message == 'V')
    syslogPri += SYSLOG_DEBUG;

  char header[64];

  uint16_t hdrLen = snprintf(header, sizeof(header), "<%u>1 - - matter-gdo - - - ", syslogPri);

  struct sockaddr_in6 dest_addr = {};
  dest_addr.sin6_family = AF_INET6;
  dest_addr.sin6_port = htons(syslogSrv.port);
  memcpy(&dest_addr.sin6_addr, &syslogSrv.IPv6, sizeof(dest_addr.sin6_addr));
  esp_netif_t *netif = get_syslog_netif();
  dest_addr.sin6_scope_id = netif ? esp_netif_get_netif_impl_index(netif) : 0;
  char address[INET6_ADDRSTRLEN] = {};
  inet6_ntoa_r(*(const ip6_addr_t *)&syslogSrv.IPv6, address, sizeof(address));

  struct iovec iov[2] = {};
  iov[0].iov_base = (void *)header;
  iov[0].iov_len = hdrLen;
  iov[1].iov_base = (void *)message;
  iov[1].iov_len = msgLen;

  struct msghdr msg = {};
  msg.msg_name = &dest_addr;
  msg.msg_namelen = sizeof(dest_addr);
  msg.msg_iov = iov;
  msg.msg_iovlen = 2;

  int delayMs = kSendIntervalMs;
  if (sendmsg(syslog_sock, &msg, 0) < 0)
  {
    int sendError = errno;
    esp_rom_printf("%s: Failed to send syslog message (errno %d)\n", TAG, sendError);
    if (sendError == ENOMEM || sendError == ENOBUFS)
      delayMs = kBufferBackoffMs;
  }

  vTaskDelay(pdMS_TO_TICKS(delayMs));
}

// Task responsible for sending log messages to the syslog server. It waits for
// notifications and processes the rolling log buffer, handling wrapped messages
// and sending them via syslog_send().
void syslog_sender_task(void *arg)
{
  char buf[512] = {};
  static bool started = false;

  while (true)
  {
    if (xTaskNotifyWait(0, 0, NULL, portMAX_DELAY) != pdTRUE)
      continue;

    // No point in continuing if the syslog server port is not set
    if (!syslogSrv.port)
      continue;

    // we need to handle the case where the buffer has wrapped and we haven't started yet (because
    // no syslog port set, so we didn't remove any messages from the buffer)
    if (!started && msgBuffer->wrapped)
    {
      xSemaphoreTakeRecursive(logMutex, portMAX_DELAY);
      // When the buffer has wrapped, the oldest data begins immediately
      // after head. Start there and process to the physical end of the buffer,
      // then continue from buffer[0].
      msgBuffer->tail = msgBuffer->head + 1;
      xSemaphoreGiveRecursive(logMutex);
      while (msgBuffer->tail < sizeof(msgBuffer->buffer))
      {
        xSemaphoreTakeRecursive(logMutex, portMAX_DELAY);
        char *p = &msgBuffer->buffer[std::min(static_cast<size_t>(msgBuffer->tail), sizeof(msgBuffer->buffer) - 1)];
        size_t maxLen = sizeof(msgBuffer->buffer) - msgBuffer->tail;
        char *nl = static_cast<char *>(memchr(p, '\n', maxLen));
        // If no newline is found, we can't determine the end of the line.
        if (!nl)
        {
          xSemaphoreGiveRecursive(logMutex);
          break;
        }

        size_t l = nl - p + 1;
        size_t copyLen = std::min(l, sizeof(buf) - 1);
        // abort if the message would exceed the buffer size
        if (msgBuffer->tail + l <= sizeof(msgBuffer->buffer))
        {
          memcpy(buf, p, copyLen);
          buf[copyLen] = '\0';
          msgBuffer->tail += l;
        }
        else
        {
          xSemaphoreGiveRecursive(logMutex);
          break;
        }

        xSemaphoreGiveRecursive(logMutex);
        syslog_send(buf, copyLen);
      }
    }

    started = true;
    xSemaphoreTakeRecursive(logMutex, portMAX_DELAY);
    bool shouldContinue = (msgBuffer->tail < msgBuffer->head);
    xSemaphoreGiveRecursive(logMutex);
    while (shouldContinue)
    {
      xSemaphoreTakeRecursive(logMutex, portMAX_DELAY);
      char *p = &msgBuffer->buffer[std::min(static_cast<size_t>(msgBuffer->tail), sizeof(msgBuffer->buffer) - 1)];
      char *nl = static_cast<char *>(memchr(p, '\n', msgBuffer->head - msgBuffer->tail));
      if (!nl)
      {
        // If no newline is found, we can't determine the end of the line.
        xSemaphoreGiveRecursive(logMutex);
        break;
      }
      size_t l = std::min(static_cast<size_t>(nl - p + 1), sizeof(buf) - 1);
      memcpy(buf, p, l);
      buf[l] = '\0';
      msgBuffer->tail += l;
      shouldContinue = msgBuffer->tail < msgBuffer->head;
      xSemaphoreGiveRecursive(logMutex);
      syslog_send(buf, l);
    }

    xSemaphoreTakeRecursive(logMutex, portMAX_DELAY);
    // If the tail has surpassed the head, it means we've wrapped on the buffer size;
    if (msgBuffer->tail > msgBuffer->head)
    {
      char *p = &msgBuffer->buffer[std::min(static_cast<size_t>(msgBuffer->tail), sizeof(msgBuffer->buffer) - 1)];
      char *nl = static_cast<char *>(memchr(msgBuffer->buffer, '\n', msgBuffer->head));
      if (!nl)
      {
        // If no newline is found, we can't determine the end of the line.
        xSemaphoreGiveRecursive(logMutex);
        continue; // go back and wait on xTaskNotifyWait()
      }
      size_t firstPartLen = sizeof(msgBuffer->buffer) - msgBuffer->tail;
      size_t secondPartLen = nl - msgBuffer->buffer + 1;
      size_t totalLen = firstPartLen + secondPartLen;
      // Limit the message copied to buf.
      size_t copyLen = std::min(totalLen, sizeof(buf) - 1);
      size_t firstCopyLen = std::min(firstPartLen, copyLen);
      size_t secondCopyLen = copyLen - firstCopyLen;
      memcpy(buf, p, firstCopyLen);
      if (secondCopyLen > 0)
        memcpy(buf + firstCopyLen, msgBuffer->buffer, secondCopyLen);
      buf[copyLen] = '\0';
      // The newline tells us how much of the circular buffer
      // was actually consumed, regardless of truncation.
      msgBuffer->tail = static_cast<uint32_t>(secondPartLen);
      xSemaphoreGiveRecursive(logMutex);
      syslog_send(buf, copyLen);
    }
    else
    {
      xSemaphoreGiveRecursive(logMutex);
    }
  }
}
#endif // CONFIG_GDO_ENABLE_SYSLOG

// Hook function for ESP logging. Captures log messages, stores them in a rolling buffer,
// and notifies the syslog task when a complete line is available.
int esp_log_hook(const char *fmt, va_list args)
{
  if (!app_log_init_done)
    return 0;

  // protect access to the rolling log buffer with a recursive mutex.
  xSemaphoreTakeRecursive(logMutex, portMAX_DELAY);
  vsnprintf(lineBuffer, LINE_BUFFER_SIZE, fmt, args);

  int written = strlen(lineBuffer);
  if (written == 0)
  {
    xSemaphoreGiveRecursive(logMutex);
    return 0;
  }
#ifdef CONFIG_GDO_LOG_TIMESTAMP
  // If timestamp is wrapped in () and not [] then message is from one of the ESP_LOGx() functions.
  // Convert the milliseconds into HH:MM:SS.mmm so it is easier to read.
  if (strchr(lineBuffer, '(') - lineBuffer == 2)
  {
    char *numptr = &lineBuffer[3];
    char *endptr;
    uint32_t num = strtoll(numptr, &endptr, 10);
    const char *ts = toHHMMSSmmm(num);
    uint32_t timestrlen = strlen(ts);
    int32_t diff = timestrlen - (int32_t)(endptr - numptr);
    int32_t max = LINE_BUFFER_SIZE - ((int32_t)(endptr - lineBuffer) + diff);
    memmove(endptr + diff, endptr, max);
    memcpy(numptr, ts, timestrlen);
    // Make sure we always end in a newline/null... which can get missed if we truncated the log message
    lineBuffer[LINE_BUFFER_SIZE - 2] = '\n';
    lineBuffer[LINE_BUFFER_SIZE - 1] = 0;
  }
  size_t len = strlen(lineBuffer);
#else
  size_t len = written;
#endif
  write(STDOUT_FILENO, lineBuffer, len);

  constexpr size_t bufferSize = sizeof(msgBuffer->buffer);
  size_t available = bufferSize - msgBuffer->head - 1;
  memcpy(&msgBuffer->buffer[msgBuffer->head], lineBuffer, std::min(available, len));
  if (available <= len)
  {
    // we wrapped on the available buffer space
    msgBuffer->wrapped = 1;
    msgBuffer->head = len - available;
    memcpy(msgBuffer->buffer, &lineBuffer[available], msgBuffer->head);
  }
  else
  {
    msgBuffer->head += len;
  }
  msgBuffer->buffer[msgBuffer->head] = 0; // null terminate
#ifdef CONFIG_GDO_ENABLE_SYSLOG
  // Only notify the syslog task if the line ends with a newline character.  Some logs come in without a newline at the end and
  // are immediately followed by another log message, so we only notify when a full line is available.
  if (lineBuffer[len - 1] == '\n' && syslogEnabledFlag)
  {
    xTaskNotify(syslogTask, 0, eSetValueWithOverwrite);
  }
#endif // CONFIG_GDO_ENABLE_SYSLOG
  xSemaphoreGiveRecursive(logMutex);

  return written;
}

// Redirect callback for CHIP logging. Formats the log message and forwards it to the ESP logging system.
void chipLogger(const char *module, uint8_t category, const char *msg, va_list args)
{
  char tag[16];
  char formatted[512];

  snprintf(tag, sizeof(tag), "chip[%s]", module);
  vsnprintf(formatted, sizeof(formatted), msg, args);
  switch (category)
  {
  case chip::Logging::LogCategory::kLogCategory_Error:
    ESP_LOGE(tag, "%s", formatted);
    break;
  case chip::Logging::LogCategory::kLogCategory_Progress:
    ESP_LOGI(tag, "%s", formatted);
    break;
  case chip::Logging::LogCategory::kLogCategory_Detail:
    ESP_LOGD(tag, "%s", formatted);
    break;
  default:
    ESP_LOGI(tag, "%s", formatted);
    break;
  }
  return;
}

#ifdef CONFIG_GDO_ENABLE_SYSLOG
bool app_log_is_syslog_enabled()
{
  return syslogEnabledFlag;
}

void app_log_set_syslog_enabled(bool enabled)
{
  syslogEnabledFlag = enabled;

  if (enabled)
  {
    // Try to discover syslog server
    if (!syslogDiscovered)
    {
      start_syslog_discovery();
    }
  }

  ESP_LOGI(TAG, "Syslog %s", enabled ? "enabled" : "disabled");
}
#endif // CONFIG_GDO_ENABLE_SYSLOG

void app_log_init()
{
  if (app_log_init_done)
    return;

  logMutex = xSemaphoreCreateRecursiveMutex();
  lineBuffer = static_cast<char *>(malloc(LINE_BUFFER_SIZE));
  msgBuffer = static_cast<logBuffer *>(malloc(sizeof(logBuffer)));
  memset(msgBuffer->buffer, 0, sizeof(msgBuffer->buffer));
  msgBuffer->wrapped = 0;
  msgBuffer->head = 0;
  msgBuffer->tail = 0;

#ifdef CONFIG_GDO_ENABLE_SYSLOG
  xTaskCreate(syslog_sender_task, "syslog_send", 4096, NULL, tskIDLE_PRIORITY + 1, &syslogTask);
  // Load syslog enabled setting from NVS (default: false/off)
  syslogEnabledFlag = read_nvs_int(cfg_syslogEnabled, static_cast<int32_t>(0)) != 0;
  ESP_LOGI(TAG, "Syslog loaded from NVS: %s", syslogEnabledFlag ? "enabled" : "disabled");
#endif // CONFIG_GDO_ENABLE_SYSLOG

  old_vprintf = esp_log_set_vprintf(esp_log_hook);
  chip::Logging::SetLogRedirectCallback(chipLogger);

  app_log_init_done = true;
}
