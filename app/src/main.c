#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/reboot.h>

LOG_MODULE_REGISTER(main);

#define MY_SSID "nxwireless-legacy"
#define MY_PASS "koalaandtreeandpuppylonglegs"
#define MQTT_BROKER_ADDR "192.168.0.253"
#define MQTT_BROKER_PORT 1883
#define CLIENT_ID "zephyr_client"
#define MQTT_TOPIC "iot/test"
#define MQTT_MSG "hello from zephyr"

/* A join takes up to about 20 s when the module gets no DHCP lease. */
#define WIFI_CONNECT_TIMEOUT K_SECONDS(60)
#define WIFI_DISCONNECT_TIMEOUT K_SECONDS(5)
#define MQTT_CONNACK_TIMEOUT_MS 10000
#define RETRY_DELAY K_SECONDS(5)

static struct net_mgmt_event_callback wifi_cb;

static K_SEM_DEFINE(wifi_connect_done, 0, 1);
static K_SEM_DEFINE(wifi_disconnect_done, 0, 1);
static volatile bool wifi_is_connected = false;

static bool mqtt_is_connected = false;

static struct mqtt_client client;
static struct sockaddr_in broker;
static uint8_t rx_buffer[2048], tx_buffer[2048];
static struct mqtt_utf8 client_id;

/*
 * The Wi-Fi module runs DHCP itself and the driver stores the result as the
 * interface address. When there is no lease, that address is 0.0.0.0 and the
 * driver still reports a successful connection.
 */
static bool wifi_has_ip(struct net_if *iface) {
  char buf[NET_IPV4_ADDR_LEN];
  struct net_if_addr *ifaddr =
      &net_if_get_config(iface)->ip.ipv4->unicast[0].ipv4;

  if (!ifaddr->is_used || ifaddr->address.in_addr.s_addr == INADDR_ANY) {
    LOG_WRN("No IPv4 address assigned (no DHCP lease)");
    return false;
  }

  net_addr_ntop(AF_INET, &ifaddr->address.in_addr, buf, sizeof(buf));
  LOG_INF("Assigned IP: %s", buf);
  return true;
}

/*
 * The driver never removes the address. There is only one slot, so an old
 * address (or 0.0.0.0) would keep the next one from being stored.
 */
static void wifi_clear_ip(struct net_if *iface) {
  struct net_if_addr *ifaddr =
      &net_if_get_config(iface)->ip.ipv4->unicast[0].ipv4;

  if (ifaddr->is_used) {
    struct in_addr addr = ifaddr->address.in_addr;
    net_if_ipv4_addr_rm(iface, &addr);
  }
}

static void wifi_event_handler(struct net_mgmt_event_callback *cb,
                               uint64_t mgmt_event, struct net_if *iface) {
  switch (mgmt_event) {
  case NET_EVENT_WIFI_CONNECT_RESULT:
    struct wifi_status *status = (struct wifi_status *)cb->info;
    if (status->status) {
      LOG_ERR("WiFi connection failed (%d)", status->status);
    } else {
      LOG_INF("WiFi successfully connected");
    }
    wifi_is_connected = status->status == 0;
    k_sem_give(&wifi_connect_done);
    break;

  case NET_EVENT_WIFI_DISCONNECT_RESULT:
    LOG_WRN("WiFi disconnected");
    wifi_is_connected = false;
    k_sem_give(&wifi_disconnect_done);
    break;
  }
}

static void mqtt_evt_handler(struct mqtt_client *c,
                             const struct mqtt_evt *evt) {
  switch (evt->type) {
  case MQTT_EVT_CONNACK:
    if (evt->result == 0) {
      LOG_WRN("MQTT connected");
      mqtt_is_connected = true;
    } else {
      LOG_ERR("MQTT connection refused: %d", evt->result);
    }
    break;

  case MQTT_EVT_DISCONNECT:
    LOG_WRN("MQTT disconnected: %d", evt->result);
    mqtt_is_connected = false;
    break;

  case MQTT_EVT_PINGRESP:
    break;

  default:
    LOG_WRN("MQTT type: %d, err: %d", evt->type, evt->result);
    break;
  }
}

static int my_mqtt_connect(void) {
  client_id.utf8 = (uint8_t *)CLIENT_ID;
  client_id.size = strlen(CLIENT_ID);

  mqtt_client_init(&client);

  client.broker = &broker;
  client.evt_cb = mqtt_evt_handler;
  client.client_id = client_id;
  client.password = NULL;
  client.user_name = NULL;

  client.protocol_version = MQTT_VERSION_3_1_1;

  client.rx_buf = rx_buffer;
  client.rx_buf_size = sizeof(rx_buffer);
  client.tx_buf = tx_buffer;
  client.tx_buf_size = sizeof(tx_buffer);

  /* See mqtt_transport_eswifi.c */
  client.transport.type = MQTT_TRANSPORT_CUSTOM;

  return mqtt_connect(&client);
}

static int mqtt_publish_message(void) {
  struct mqtt_publish_param param = {0};

  param.message.topic.qos = MQTT_QOS_0_AT_MOST_ONCE;
  param.message.topic.topic.utf8 = (uint8_t *)MQTT_TOPIC;
  param.message.topic.topic.size = strlen(MQTT_TOPIC);
  param.message.payload.data = (uint8_t *)MQTT_MSG;
  param.message.payload.len = strlen(MQTT_MSG);
  param.message_id = sys_rand32_get();
  param.dup_flag = 0;
  param.retain_flag = 0;

  int rc = mqtt_publish(&client, &param);
  if (rc) {
    LOG_ERR("Publish failed: %d", rc);
  } else {
    LOG_INF("Message published");
  }
  return rc;
}

static bool wifi_connect(struct net_if *iface) {
  struct wifi_connect_req_params cnx_params = {
      .ssid = MY_SSID,
      .ssid_length = strlen(MY_SSID),
      .psk = MY_PASS,
      .psk_length = strlen(MY_PASS),
      .security = WIFI_SECURITY_TYPE_PSK,
      .channel = WIFI_CHANNEL_ANY,
      .timeout = SYS_FOREVER_MS,
  };

  wifi_clear_ip(iface);
  k_sem_reset(&wifi_connect_done);

  LOG_INF("Connecting to WiFi network %s", MY_SSID);
  int ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &cnx_params,
                     sizeof(cnx_params));
  if (ret) {
    LOG_ERR("WiFi connect request failed: %d", ret);
    return false;
  }

  if (k_sem_take(&wifi_connect_done, WIFI_CONNECT_TIMEOUT)) {
    LOG_ERR("WiFi connect timed out");
    return false;
  }

  return wifi_is_connected && wifi_has_ip(iface);
}

static void wifi_disconnect(struct net_if *iface) {
  k_sem_reset(&wifi_disconnect_done);
  if (net_mgmt(NET_REQUEST_WIFI_DISCONNECT, iface, NULL, 0) == 0) {
    k_sem_take(&wifi_disconnect_done, WIFI_DISCONNECT_TIMEOUT);
  }
}

/* Process incoming packets and keep the connection alive. */
static int mqtt_process(void) {
  int ret = mqtt_input(&client);
  if (ret == 0 || ret == -EAGAIN) {
    ret = mqtt_live(&client);
  }
  return ret == -EAGAIN ? 0 : ret;
}

/* Connect to the broker, publish, and return when the connection is lost. */
static void mqtt_run(const struct gpio_dt_spec *led) {
  int ret = my_mqtt_connect();
  if (ret) {
    LOG_ERR("MQTT connect failed: %d", ret);
    return;
  }
  LOG_INF("MQTT connection started");

  int64_t deadline = k_uptime_get() + MQTT_CONNACK_TIMEOUT_MS;
  while (ret == 0 && !mqtt_is_connected && k_uptime_get() < deadline) {
    k_sleep(K_MSEC(200));
    ret = mqtt_process();
  }

  if (!mqtt_is_connected) {
    LOG_ERR("No MQTT connection: %d", ret);
    return;
  }

  if (mqtt_publish_message()) {
    return;
  }

  /* Blink the LED while connected */
  while (mqtt_is_connected && wifi_is_connected) {
    gpio_pin_toggle_dt(led);
    k_sleep(K_MSEC(1000));
    ret = mqtt_process();
    if (ret) {
      LOG_ERR("MQTT connection lost: %d", ret);
      return;
    }
  }
}

int main(void) {
  const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
  struct net_if *iface = net_if_get_default();

  LOG_INF("Firmware version: %s", GIT_VERSION);

  gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);

  net_mgmt_init_event_callback(&wifi_cb, wifi_event_handler,
                               NET_EVENT_WIFI_CONNECT_RESULT |
                                   NET_EVENT_WIFI_DISCONNECT_RESULT);

  net_mgmt_add_event_callback(&wifi_cb);

  broker.sin_family = AF_INET;
  broker.sin_port = htons(MQTT_BROKER_PORT);
  zsock_inet_pton(AF_INET, MQTT_BROKER_ADDR, &broker.sin_addr);

  while (!wifi_connect(iface)) {
    wifi_disconnect(iface);
    LOG_INF("Retrying WiFi");
    k_sleep(RETRY_DELAY);
  }

  mqtt_run(&led);

  /*
   * Restart instead of reconnecting. In the es-WiFi driver, closing a socket
   * can leave its read_work timer running, and opening the next socket
   * initializes that active timer again. This corrupts the kernel timeout list
   * and hangs the system (seen with Zephyr v4.5.0). Retrying WiFi above is safe
   * as no socket has been opened yet.
   */
  LOG_WRN("Restarting to reconnect");
  k_sleep(RETRY_DELAY);
  sys_reboot(SYS_REBOOT_COLD);
}
