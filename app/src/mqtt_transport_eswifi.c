/*
 * MQTT transport for the es-WiFi (ISM43362) offloaded sockets.
 *
 * Zephyr's TCP transport publishes with sendmsg(), which the es-WiFi driver
 * does not implement, so every publish fails with -EOPNOTSUPP (-95). This
 * transport only uses send(). It also works around two other driver quirks:
 *  - some errors are returned directly instead of through errno;
 *  - a non-blocking recv() without data can return 0, which normally means that
 *    the connection was closed.
 */
#include <errno.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/socket.h>

static int socket_error(int ret) { return ret == -1 ? -errno : ret; }

int mqtt_client_custom_transport_connect(struct mqtt_client *client) {
  int sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (sock < 0) {
    return -errno;
  }

  int ret = zsock_connect(sock, client->broker, sizeof(struct sockaddr_in));
  if (ret < 0) {
    ret = socket_error(ret);
    (void)zsock_close(sock);
    return ret;
  }

  client->transport.tcp.sock = sock;
  return 0;
}

int mqtt_client_custom_transport_write(struct mqtt_client *client,
                                       const uint8_t *data, uint32_t datalen) {
  while (datalen > 0) {
    int ret = zsock_send(client->transport.tcp.sock, data, datalen, 0);
    if (ret < 0) {
      return socket_error(ret);
    }
    data += ret;
    datalen -= ret;
  }
  return 0;
}

int mqtt_client_custom_transport_write_msg(struct mqtt_client *client,
                                           const struct msghdr *message) {
  for (size_t i = 0; i < message->msg_iovlen; i++) {
    int ret = mqtt_client_custom_transport_write(
        client, message->msg_iov[i].iov_base, message->msg_iov[i].iov_len);
    if (ret < 0) {
      return ret;
    }
  }
  return 0;
}

int mqtt_client_custom_transport_read(struct mqtt_client *client, uint8_t *data,
                                      uint32_t buflen, bool shall_block) {
  int sock = client->transport.tcp.sock;
  int ret = zsock_recv(sock, data, buflen, shall_block ? 0 : ZSOCK_MSG_DONTWAIT);
  if (ret < 0) {
    return socket_error(ret);
  }

  if (ret == 0 && !shall_block) {
    /* No data or closed? The driver's poll() fails with EINVAL when closed. */
    struct zsock_pollfd fds = {.fd = sock, .events = ZSOCK_POLLIN};
    if (zsock_poll(&fds, 1, 0) < 0 && errno == EINVAL) {
      return 0;
    }
    return -EAGAIN;
  }
  return ret;
}

int mqtt_client_custom_transport_disconnect(struct mqtt_client *client) {
  int ret = zsock_close(client->transport.tcp.sock);
  return ret < 0 ? socket_error(ret) : 0;
}
