#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/video/arducam_mega.h>
#include <zephyr/kernel.h>
#include <zephyr/net/dhcpv4_server.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/wifi.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/wifi_utils.h>
#include <zephyr/sys/util.h>

#include <net/wifi_ready.h>

#define CAMERA_NODE DT_NODELABEL(arducam_mega0)

#define CAMERA_STREAM_UUID_SERVICE_VAL \
	BT_UUID_128_ENCODE(0x36f5f2c0, 0x29a4, 0x4bf6, 0xb5c5, 0x7e0f3d5c0001)
#define CAMERA_STREAM_UUID_DATA_VAL \
	BT_UUID_128_ENCODE(0x36f5f2c0, 0x29a4, 0x4bf6, 0xb5c5, 0x7e0f3d5c0002)
#define CAMERA_STREAM_UUID_CTRL_VAL \
	BT_UUID_128_ENCODE(0x36f5f2c0, 0x29a4, 0x4bf6, 0xb5c5, 0x7e0f3d5c0003)

#define CAMERA_DATA_ATTR_INDEX 2
#define CAMERA_CTRL_ATTR_INDEX 5

#define BLE_TX_CHUNK_MAX 495
#define BLE_TX_BUF_COUNT 24
#define CAMERA_PIPELINE_BUF_COUNT 2

#define WIFI_SOFTAP_SSID "WiFi_BLE_Camera_AP"
#define WIFI_SOFTAP_PSK "CameraSoftAP123"
#define WIFI_SOFTAP_REG_DOMAIN "00"
#define WIFI_SOFTAP_CHANNEL 6
#define WIFI_SOFTAP_DHCP_POOL_START "192.168.4.10"
#define WIFI_STREAM_PORT 5001
#define WIFI_CTRL_PORT 5002

#define WIFI_STREAM_THREAD_STACK_SIZE 4096
#define WIFI_CTRL_THREAD_STACK_SIZE 4096
#define WIFI_START_THREAD_STACK_SIZE 4096
#define WIFI_CTRL_FRAME_MAGIC_CMD 0xA5U
#define WIFI_CTRL_FRAME_MAGIC_STATUS 0x5AU
#define WIFI_CTRL_FRAME_MAX_PAYLOAD 32U

#define WIFI_AP_MGMT_EVENTS (NET_EVENT_WIFI_AP_ENABLE_RESULT | NET_EVENT_WIFI_AP_STA_CONNECTED | \
			     NET_EVENT_WIFI_AP_STA_DISCONNECTED)

enum camera_ctrl_cmd {
	CAMERA_CTRL_SET_STREAM = 0x01,
	CAMERA_CTRL_SET_STREAM_RES = 0x02,
	CAMERA_CTRL_SNAPSHOT = 0x03,
	CAMERA_CTRL_GET_STATUS = 0x04,
};

enum camera_ctrl_evt {
	CAMERA_EVT_STATUS = 0x81,
};

enum camera_ctrl_rc {
	CAMERA_RC_OK = 0,
	CAMERA_RC_BAD_LEN = 1,
	CAMERA_RC_BAD_VALUE = 2,
	CAMERA_RC_INTERNAL = 3,
};

struct camera_profile {
	const char *name;
	uint8_t resolution_id;
	uint16_t width;
	uint16_t height;
};

struct ble_tx_buf {
	void *fifo_reserved;
	struct bt_gatt_notify_params params;
	uint8_t data[BLE_TX_CHUNK_MAX];
};

BUILD_ASSERT(DT_NODE_HAS_STATUS(CAMERA_NODE, okay), "ArduCAM node is not enabled");

K_FIFO_DEFINE(ble_tx_free_fifo);
K_MUTEX_DEFINE(ble_state_lock);
K_MUTEX_DEFINE(camera_ctrl_lock);

static const struct camera_profile camera_profiles[] = {
	{"R96", MEGA_RESOLUTION_96X96, 96, 96},
	{"R128", MEGA_RESOLUTION_128X128, 128, 128},
	{"QVGA", MEGA_RESOLUTION_QVGA, 320, 240},
	{"R320", MEGA_RESOLUTION_320X320, 320, 320},
	{"VGA", MEGA_RESOLUTION_VGA, 640, 480},
	{"HD", MEGA_RESOLUTION_HD, 1280, 720},
	{"UXGA", MEGA_RESOLUTION_UXGA, 1600, 1200},
	{"FHD", MEGA_RESOLUTION_FHD, 1920, 1080},
};

static struct ble_tx_buf ble_tx_pool[BLE_TX_BUF_COUNT];
static struct bt_conn *ble_conn;
static bool ble_data_notify_enabled;
static bool ble_ctrl_notify_enabled;
static struct k_work_delayable ble_link_tune_work;
static struct net_mgmt_event_callback wifi_sap_mgmt_cb;
static bool camera_pipeline_active;
static uint8_t camera_pipeline_resolution_id = 0xFFU;
static struct video_buffer *camera_pipeline_buffers[CAMERA_PIPELINE_BUF_COUNT];
static bool wifi_ready_status;
static bool wifi_ap_started;
static int wifi_listen_fd = -1;
static int wifi_client_fd = -1;
static int wifi_ctrl_listen_fd = -1;
static int wifi_ctrl_client_fd = -1;

static bool stream_enabled;
static uint8_t stream_resolution_id = MEGA_RESOLUTION_QVGA;
static bool snapshot_pending;
static uint8_t snapshot_resolution_id = MEGA_RESOLUTION_QVGA;
static uint8_t last_control_rc = CAMERA_RC_OK;

K_MUTEX_DEFINE(wifi_stream_lock);
K_MUTEX_DEFINE(wifi_ctrl_lock);
K_SEM_DEFINE(wifi_ready_state_changed_sem, 0, 1);
K_SEM_DEFINE(wifi_stream_server_start_sem, 0, 1);
K_SEM_DEFINE(wifi_ctrl_server_start_sem, 0, 1);
K_THREAD_STACK_DEFINE(wifi_stream_thread_stack, WIFI_STREAM_THREAD_STACK_SIZE);
K_THREAD_STACK_DEFINE(wifi_ctrl_thread_stack, WIFI_CTRL_THREAD_STACK_SIZE);
K_THREAD_STACK_DEFINE(wifi_start_thread_stack, WIFI_START_THREAD_STACK_SIZE);
static struct k_thread wifi_stream_thread;
static struct k_thread wifi_ctrl_thread;
static struct k_thread wifi_start_thread;

static const struct bt_le_conn_param preferred_conn_param = BT_LE_CONN_PARAM_INIT(6, 6, 0, 400);

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, CAMERA_STREAM_UUID_SERVICE_VAL),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static const struct camera_profile *camera_profile_by_id(uint8_t resolution_id)
{
	for (size_t i = 0; i < ARRAY_SIZE(camera_profiles); i++) {
		if (camera_profiles[i].resolution_id == resolution_id) {
			return &camera_profiles[i];
		}
	}

	return NULL;
}

static const char *camera_profile_name(uint8_t resolution_id)
{
	const struct camera_profile *profile = camera_profile_by_id(resolution_id);

	return profile ? profile->name : "UNK";
}

static const char *phy_to_str(uint8_t phy)
{
	switch (phy) {
	case BT_GAP_LE_PHY_1M:
		return "1M";
	case BT_GAP_LE_PHY_2M:
		return "2M";
	case BT_GAP_LE_PHY_CODED:
		return "CODED";
	default:
		return "UNKNOWN";
	}
}

static struct bt_conn *ble_get_conn_ref(void)
{
	struct bt_conn *conn = NULL;

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	if (ble_conn != NULL) {
		conn = bt_conn_ref(ble_conn);
	}
	k_mutex_unlock(&ble_state_lock);

	return conn;
}

static struct bt_conn *ble_get_data_conn_ref_if_ready(void)
{
	struct bt_conn *conn = NULL;

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	if (ble_conn != NULL && ble_data_notify_enabled) {
		conn = bt_conn_ref(ble_conn);
	}
	k_mutex_unlock(&ble_state_lock);

	return conn;
}

static bool ble_stream_active(void)
{
	bool ready;

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	ready = (ble_conn != NULL && ble_data_notify_enabled);
	k_mutex_unlock(&ble_state_lock);

	return ready;
}

static bool wifi_stream_client_connected(void)
{
	bool connected;

	k_mutex_lock(&wifi_stream_lock, K_FOREVER);
	connected = (wifi_client_fd >= 0);
	k_mutex_unlock(&wifi_stream_lock);

	return connected;
}

static bool camera_transport_active(void)
{
	return ble_stream_active() || wifi_stream_client_connected();
}

static int ble_control_notify(const uint8_t *data, uint16_t len);
static int wifi_control_notify(const uint8_t *data, uint16_t len);
static void ble_control_send_status(void);
static void wifi_ctrl_close_client_locked(void);

static void camera_status_build(uint8_t status[7])
{
	bool data_notify;
	bool ctrl_notify;

	k_mutex_lock(&camera_ctrl_lock, K_FOREVER);
	status[0] = CAMERA_EVT_STATUS;
	status[1] = stream_enabled ? 1U : 0U;
	status[2] = stream_resolution_id;
	status[3] = snapshot_pending ? 1U : 0U;
	status[4] = last_control_rc;
	k_mutex_unlock(&camera_ctrl_lock);
	k_mutex_lock(&ble_state_lock, K_FOREVER);
	data_notify = ble_data_notify_enabled;
	ctrl_notify = ble_ctrl_notify_enabled;
	k_mutex_unlock(&ble_state_lock);
	status[5] = data_notify ? 1U : 0U;
	status[6] = ctrl_notify ? 1U : 0U;
}

static uint8_t camera_control_apply(const uint8_t *data, uint16_t len)
{
	uint8_t cmd;
	uint8_t rc = CAMERA_RC_OK;

	if (len < 1U) {
		return CAMERA_RC_BAD_LEN;
	}

	cmd = data[0];

	k_mutex_lock(&camera_ctrl_lock, K_FOREVER);
	switch (cmd) {
	case CAMERA_CTRL_SET_STREAM:
		if (len < 2U || (data[1] != 0U && data[1] != 1U)) {
			rc = CAMERA_RC_BAD_LEN;
			break;
		}
		stream_enabled = (data[1] == 1U);
		break;

	case CAMERA_CTRL_SET_STREAM_RES:
		if (len < 2U) {
			rc = CAMERA_RC_BAD_LEN;
			break;
		}
		if (camera_profile_by_id(data[1]) == NULL) {
			rc = CAMERA_RC_BAD_VALUE;
			break;
		}
		stream_resolution_id = data[1];
		break;

	case CAMERA_CTRL_SNAPSHOT:
		if (len >= 2U && camera_profile_by_id(data[1]) != NULL) {
			snapshot_resolution_id = data[1];
		} else if (len >= 2U) {
			rc = CAMERA_RC_BAD_VALUE;
			break;
		}
		snapshot_pending = true;
		break;

	case CAMERA_CTRL_GET_STATUS:
		break;

	default:
		rc = CAMERA_RC_BAD_VALUE;
		break;
	}
	last_control_rc = rc;
	k_mutex_unlock(&camera_ctrl_lock);

	return rc;
}

static int ble_start_advertising(void)
{
	int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	if (err == -EALREADY) {
		return 0;
	}

	if (err) {
		printk("bt_le_adv_start failed (%d)\n", err);
		return err;
	}

	printk("BLE_ADV started\n");
	return 0;
}

static void data_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	ble_data_notify_enabled = (value == BT_GATT_CCC_NOTIFY);
	k_mutex_unlock(&ble_state_lock);

	printk("BLE_DATA_NOTIFY %s\n", ble_data_notify_enabled ? "on" : "off");
}

static void ctrl_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	ble_ctrl_notify_enabled = (value == BT_GATT_CCC_NOTIFY);
	k_mutex_unlock(&ble_state_lock);

	printk("BLE_CTRL_NOTIFY %s\n", ble_ctrl_notify_enabled ? "on" : "off");
	ble_control_send_status();
}

static ssize_t control_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			    uint16_t len, uint16_t offset)
{
	uint8_t status[7];

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	camera_status_build(status);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, status, sizeof(status));
}

static ssize_t control_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			     const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	const uint8_t *data = buf;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(flags);

	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (len < 1U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	(void)camera_control_apply(data, len);
	ble_control_send_status();

	return len;
}

BT_GATT_SERVICE_DEFINE(camera_stream_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(CAMERA_STREAM_UUID_SERVICE_VAL)),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(CAMERA_STREAM_UUID_DATA_VAL),
			       BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE,
			       NULL, NULL, NULL),
	BT_GATT_CCC(data_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(CAMERA_STREAM_UUID_CTRL_VAL),
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE |
				       BT_GATT_CHRC_WRITE_WITHOUT_RESP | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
			       control_read, control_write, NULL),
	BT_GATT_CCC(ctrl_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE));

static int ble_control_notify(const uint8_t *data, uint16_t len)
{
	struct bt_conn *conn = NULL;
	int ret;

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	if (ble_conn != NULL && ble_ctrl_notify_enabled) {
		conn = bt_conn_ref(ble_conn);
	}
	k_mutex_unlock(&ble_state_lock);

	if (conn == NULL) {
		return -ENOTCONN;
	}

	ret = bt_gatt_notify(conn, &camera_stream_svc.attrs[CAMERA_CTRL_ATTR_INDEX], data, len);
	bt_conn_unref(conn);

	return ret;
}

static int wifi_control_notify(const uint8_t *data, uint16_t len)
{
	uint8_t frame[2 + WIFI_CTRL_FRAME_MAX_PAYLOAD];
	int fd;
	size_t offset = 0;

	if (len > WIFI_CTRL_FRAME_MAX_PAYLOAD) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&wifi_ctrl_lock, K_FOREVER);
	fd = wifi_ctrl_client_fd;
	k_mutex_unlock(&wifi_ctrl_lock);

	if (fd < 0) {
		return -ENOTCONN;
	}

	frame[0] = WIFI_CTRL_FRAME_MAGIC_STATUS;
	frame[1] = (uint8_t)len;
	memcpy(&frame[2], data, len);

	while (offset < len + 2U) {
		ssize_t sent = zsock_send(fd, frame + offset, (len + 2U) - offset, 0);

		if (sent < 0) {
			int err = -errno;

			if (err == -EAGAIN || err == -EWOULDBLOCK) {
				k_sleep(K_MSEC(1));
				continue;
			}

			k_mutex_lock(&wifi_ctrl_lock, K_FOREVER);
			if (wifi_ctrl_client_fd == fd) {
				wifi_ctrl_close_client_locked();
			}
			k_mutex_unlock(&wifi_ctrl_lock);
			return err;
		}

		if (sent == 0) {
			k_mutex_lock(&wifi_ctrl_lock, K_FOREVER);
			if (wifi_ctrl_client_fd == fd) {
				wifi_ctrl_close_client_locked();
			}
			k_mutex_unlock(&wifi_ctrl_lock);
			return -ECONNRESET;
		}

		offset += (size_t)sent;
	}

	return 0;
}

static void ble_control_send_status(void)
{
	uint8_t status[7];

	camera_status_build(status);

	(void)ble_control_notify(status, sizeof(status));
	(void)wifi_control_notify(status, sizeof(status));
}

static uint16_t ble_payload_size(struct bt_conn *conn)
{
	uint16_t mtu = bt_gatt_get_mtu(conn);

	if (mtu <= 3U) {
		return 20U;
	}

	return MIN((uint16_t)(mtu - 3U), (uint16_t)BLE_TX_CHUNK_MAX);
}

static void ble_notify_done(struct bt_conn *conn, void *user_data)
{
	struct ble_tx_buf *tx = user_data;

	ARG_UNUSED(conn);
	k_fifo_put(&ble_tx_free_fifo, tx);
}

static int ble_send_chunk(struct bt_conn *conn, const uint8_t *data, size_t len)
{
	struct ble_tx_buf *tx = k_fifo_get(&ble_tx_free_fifo, K_SECONDS(12));
	int err;

	if (tx == NULL) {
		return -EAGAIN;
	}

	memcpy(tx->data, data, len);
	tx->params.attr = &camera_stream_svc.attrs[CAMERA_DATA_ATTR_INDEX];
	tx->params.data = tx->data;
	tx->params.len = (uint16_t)len;
	tx->params.func = ble_notify_done;
	tx->params.user_data = tx;

	err = bt_gatt_notify_cb(conn, &tx->params);
	if (err) {
		k_fifo_put(&ble_tx_free_fifo, tx);
	}

	return err;
}

static int ble_send_bytes(const uint8_t *data, size_t len)
{
	struct bt_conn *conn = ble_get_data_conn_ref_if_ready();
	int err = 0;
	size_t offset = 0;
	uint16_t chunk;

	if (conn == NULL) {
		return -ENOTCONN;
	}

	chunk = ble_payload_size(conn);

	while (offset < len) {
		size_t to_send = MIN((size_t)chunk, len - offset);

		err = ble_send_chunk(conn, &data[offset], to_send);
		if (err) {
			break;
		}

		offset += to_send;
	}

	bt_conn_unref(conn);
	return err;
}

static void wifi_stream_close_client_locked(void)
{
	if (wifi_client_fd >= 0) {
		(void)zsock_close(wifi_client_fd);
		wifi_client_fd = -1;
		printk("WIFI_STREAM client disconnected\n");
	}
}

static void wifi_ctrl_close_client_locked(void)
{
	if (wifi_ctrl_client_fd >= 0) {
		(void)zsock_close(wifi_ctrl_client_fd);
		wifi_ctrl_client_fd = -1;
		printk("WIFI_CTRL client disconnected\n");
	}
}

static int wifi_send_bytes(const uint8_t *data, size_t len)
{
	int fd;
	size_t offset = 0;

	k_mutex_lock(&wifi_stream_lock, K_FOREVER);
	fd = wifi_client_fd;
	k_mutex_unlock(&wifi_stream_lock);

	if (fd < 0) {
		return -ENOTCONN;
	}

	while (offset < len) {
		ssize_t sent = zsock_send(fd, data + offset, len - offset, 0);

		if (sent < 0) {
			int err = -errno;

			if (err == -EAGAIN || err == -EWOULDBLOCK) {
				k_sleep(K_MSEC(1));
				continue;
			}

			k_mutex_lock(&wifi_stream_lock, K_FOREVER);
			if (wifi_client_fd == fd) {
				wifi_stream_close_client_locked();
			}
			k_mutex_unlock(&wifi_stream_lock);
			return err;
		}

		if (sent == 0) {
			k_mutex_lock(&wifi_stream_lock, K_FOREVER);
			if (wifi_client_fd == fd) {
				wifi_stream_close_client_locked();
			}
			k_mutex_unlock(&wifi_stream_lock);
			return -ECONNRESET;
		}

		offset += (size_t)sent;
	}

	return 0;
}

static int transport_send_bytes(const uint8_t *data, size_t len)
{
	int ble_err = -ENOTCONN;
	int wifi_err = -ENOTCONN;
	bool sent = false;

	if (ble_stream_active()) {
		ble_err = ble_send_bytes(data, len);
		if (ble_err == 0) {
			sent = true;
		}
	}

	if (wifi_stream_client_connected()) {
		wifi_err = wifi_send_bytes(data, len);
		if (wifi_err == 0) {
			sent = true;
		}
	}

	if (sent) {
		return 0;
	}

	if (ble_err != -ENOTCONN) {
		return ble_err;
	}

	return wifi_err;
}

static int camera_pipeline_stop(const struct device *video)
{
	struct video_buffer *buf = NULL;
	int ret = 0;
	bool released[ARRAY_SIZE(camera_pipeline_buffers)] = {0};

	if (!camera_pipeline_active) {
		for (size_t i = 0; i < ARRAY_SIZE(camera_pipeline_buffers); i++) {
			camera_pipeline_buffers[i] = NULL;
		}
		camera_pipeline_resolution_id = 0xFFU;
		return 0;
	}

	ret = video_stream_stop(video, VIDEO_BUF_TYPE_OUTPUT);
	if (ret) {
		printk("video_stream_stop failed (%d)\n", ret);
	}

	for (int i = 0; i < 100; i++) {
		while (video_dequeue(video, &buf, K_MSEC(5)) == 0) {
			for (size_t j = 0; j < ARRAY_SIZE(camera_pipeline_buffers); j++) {
				if (camera_pipeline_buffers[j] == buf) {
					released[j] = true;
					break;
				}
			}
			video_buffer_release(buf);
			buf = NULL;
		}
		k_sleep(K_MSEC(1));
	}

	for (size_t i = 0; i < ARRAY_SIZE(camera_pipeline_buffers); i++) {
		if (camera_pipeline_buffers[i] != NULL && !released[i]) {
			video_buffer_release(camera_pipeline_buffers[i]);
		}
		camera_pipeline_buffers[i] = NULL;
	}

	camera_pipeline_active = false;
	camera_pipeline_resolution_id = 0xFFU;
	return ret;
}

static int camera_pipeline_start(const struct device *video, const struct camera_profile *profile)
{
	int ret;
	struct video_format fmt = {
		.type = VIDEO_BUF_TYPE_OUTPUT,
		.pixelformat = VIDEO_PIX_FMT_JPEG,
		.width = profile->width,
		.height = profile->height,
	};

	if (camera_pipeline_active && camera_pipeline_resolution_id == profile->resolution_id) {
		return 0;
	}

	(void)camera_pipeline_stop(video);

	for (size_t i = 0; i < ARRAY_SIZE(camera_pipeline_buffers); i++) {
		camera_pipeline_buffers[i] = video_buffer_alloc(4096, K_NO_WAIT);
		if (camera_pipeline_buffers[i] == NULL) {
			printk("video_buffer_alloc failed at %u\n", (unsigned int)i);
			ret = -ENOMEM;
			goto fail;
		}

		camera_pipeline_buffers[i]->type = VIDEO_BUF_TYPE_OUTPUT;
		ret = video_enqueue(video, camera_pipeline_buffers[i]);
		if (ret) {
			printk("video_enqueue failed (%d)\n", ret);
			goto fail;
		}
	}

	ret = video_set_format(video, &fmt);
	if (ret) {
		printk("video_set_format failed (%d)\n", ret);
		goto fail;
	}

	ret = video_stream_start(video, VIDEO_BUF_TYPE_OUTPUT);
	if (ret) {
		printk("video_stream_start failed (%d)\n", ret);
		goto fail;
	}

	camera_pipeline_active = true;
	camera_pipeline_resolution_id = profile->resolution_id;
	return 0;

fail:
	(void)camera_pipeline_stop(video);
	return ret;
}

static int capture_single_jpeg(const struct device *video, const struct camera_profile *profile,
			       bool capture_is_snapshot)
{
	int ret = 0;
	bool header_sent = false;
	bool frame_done = false;
	uint8_t prev = 0;
	uint32_t empty_chunks = 0;
	uint32_t total_sent = 0;
	int64_t deadline = k_uptime_get() + 12000;
	struct video_buffer *buf = NULL;
	const uint8_t frame_start[3] = {0xFF, 0xAA, 0x01};
	const uint8_t frame_end[2] = {0xFF, 0xBB};
	const uint8_t zero_len[4] = {0};
	const uint8_t frame_type = capture_is_snapshot ? 0x02U : 0x01U;
	const uint8_t meta = (uint8_t)(((profile->resolution_id & 0x0FU) << 4) | (frame_type & 0x0FU));

	if (!camera_transport_active()) {
		return -ENOTCONN;
	}

	ret = camera_pipeline_start(video, profile);
	if (ret) {
		return ret;
	}

	do {
		if (k_uptime_get() > deadline) {
			printk("capture timeout before JPEG end marker\n");
			ret = -ETIMEDOUT;
			break;
		}

		ret = video_dequeue(video, &buf, K_MSEC(200));
		if (ret) {
			if (ret == -EAGAIN || ret == -ETIMEDOUT) {
				continue;
			}
			printk("video_dequeue failed (%d)\n", ret);
			break;
		}

		if (!header_sent) {
			header_sent = true;
			ret = transport_send_bytes(frame_start, sizeof(frame_start));
			if (!ret) {
				ret = transport_send_bytes(zero_len, sizeof(zero_len));
			}
			if (!ret) {
				ret = transport_send_bytes(&meta, sizeof(meta));
			}
			if (ret) {
				printk("CAM transport header send failed (%d)\n", ret);
				video_buffer_release(buf);
				buf = NULL;
				break;
			}
		}

		if (buf->bytesused > 0U) {
			ret = transport_send_bytes(buf->buffer, buf->bytesused);
			if (ret) {
				printk("CAM transport payload send failed (%d)\n", ret);
				video_buffer_release(buf);
				buf = NULL;
				break;
			}
		}

		total_sent += buf->bytesused;
		if (buf->bytesused == 0U) {
			empty_chunks++;
			if (empty_chunks > 10U) {
				printk("too many empty video buffers\n");
				ret = -EIO;
				video_buffer_release(buf);
				buf = NULL;
				break;
			}
		}

		for (uint32_t i = 0; i < buf->bytesused; i++) {
			uint8_t cur = buf->buffer[i];

			if (prev == 0xFFU && cur == 0xD9U) {
				frame_done = true;
				break;
			}
			prev = cur;
		}

		if (buf->bytesused != 0U) {
			empty_chunks = 0U;
		}

		ret = video_enqueue(video, buf);
		if (ret) {
			printk("video re-enqueue failed (%d)\n", ret);
			video_buffer_release(buf);
			buf = NULL;
			break;
		}
		buf = NULL;
	} while (!frame_done);

	if (ret == 0) {
		ret = transport_send_bytes(frame_end, sizeof(frame_end));
		if (ret) {
			printk("CAM transport frame end send failed (%d)\n", ret);
		}
	}

	if (buf != NULL) {
		video_buffer_release(buf);
		buf = NULL;
	}

	if (ret == 0) {
		printk("IMAGE_SENT bytes=%u res=%s\n", total_sent, profile->name);
	}

	if (ret != 0) {
		(void)camera_pipeline_stop(video);
	}

	return ret;
}

static void wifi_mgmt_event_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				    struct net_if *iface)
{
	ARG_UNUSED(iface);

	switch (mgmt_event) {
	case NET_EVENT_WIFI_AP_ENABLE_RESULT: {
		const struct wifi_status *status = (const struct wifi_status *)cb->info;

		if (status && status->status == 0) {
			wifi_ap_started = true;
			printk("WIFI_AP enabled ssid=%s channel=%d\n", WIFI_SOFTAP_SSID, WIFI_SOFTAP_CHANNEL);
			k_sem_give(&wifi_stream_server_start_sem);
			k_sem_give(&wifi_ctrl_server_start_sem);
		} else {
			printk("WIFI_AP enable failed status=%d\n", status ? status->status : -1);
		}
		break;
	}
	case NET_EVENT_WIFI_AP_STA_CONNECTED:
		printk("WIFI_AP station connected\n");
		break;
	case NET_EVENT_WIFI_AP_STA_DISCONNECTED:
		printk("WIFI_AP station disconnected\n");
		break;
	default:
		break;
	}
}

static int wifi_set_reg_domain(void)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_reg_domain regd = {0};
	int ret;

	if (!iface) {
		return -ENODEV;
	}

	regd.oper = WIFI_MGMT_SET;
	strncpy(regd.country_code, WIFI_SOFTAP_REG_DOMAIN, WIFI_COUNTRY_CODE_LEN + 1);

	ret = net_mgmt(NET_REQUEST_WIFI_REG_DOMAIN, iface, &regd, sizeof(regd));
	if (ret) {
		printk("WIFI_AP reg domain set failed (%d)\n", ret);
		return ret;
	}

	printk("WIFI_AP reg domain=%s\n", WIFI_SOFTAP_REG_DOMAIN);
	return 0;
}

static int wifi_configure_ipv4_and_dhcp(void)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct in_addr ap_addr;
	struct in_addr netmask;
	struct in_addr gw;
	struct in_addr pool;
	int ret;

	if (!iface) {
		return -ENODEV;
	}

	if (net_addr_pton(AF_INET, "192.168.4.1", &ap_addr) < 0 ||
	    net_addr_pton(AF_INET, "255.255.255.0", &netmask) < 0 ||
	    net_addr_pton(AF_INET, "192.168.4.1", &gw) < 0 ||
	    net_addr_pton(AF_INET, WIFI_SOFTAP_DHCP_POOL_START, &pool) < 0) {
		return -EINVAL;
	}

	(void)net_if_up(iface);

	if (net_if_ipv4_addr_add(iface, &ap_addr, NET_ADDR_MANUAL, 0) == NULL) {
		printk("WIFI_AP ipv4 addr add failed\n");
		return -EADDRNOTAVAIL;
	}

	(void)net_if_ipv4_set_netmask_by_addr(iface, &ap_addr, &netmask);
	net_if_ipv4_set_gw(iface, &gw);

	ret = net_dhcpv4_server_start(iface, &pool);
	if (ret && ret != -EALREADY) {
		printk("WIFI_AP dhcp start failed (%d)\n", ret);
		return ret;
	}

	printk("WIFI_AP dhcp pool start=%s\n", WIFI_SOFTAP_DHCP_POOL_START);
	return 0;
}

static int wifi_softap_enable(void)
{
	struct net_if *iface = net_if_get_first_wifi();
	struct wifi_connect_req_params params = {0};
	int ret;

	if (!iface) {
		return -ENODEV;
	}

	params.ssid = (const uint8_t *)WIFI_SOFTAP_SSID;
	params.ssid_length = (uint8_t)strlen(WIFI_SOFTAP_SSID);
	params.psk = (const uint8_t *)WIFI_SOFTAP_PSK;
	params.psk_length = (uint8_t)strlen(WIFI_SOFTAP_PSK);
	params.security = WIFI_SECURITY_TYPE_PSK;
	params.mfp = WIFI_MFP_OPTIONAL;
	params.band = WIFI_FREQ_BAND_2_4_GHZ;
	params.channel = WIFI_SOFTAP_CHANNEL;
	params.timeout = SYS_FOREVER_MS;

	if (!wifi_utils_validate_chan(params.band, params.channel)) {
		printk("WIFI_AP invalid channel=%d\n", params.channel);
		return -EINVAL;
	}

	ret = net_mgmt(NET_REQUEST_WIFI_AP_ENABLE, iface, &params, sizeof(params));
	if (ret) {
		printk("WIFI_AP enable request failed (%d)\n", ret);
		return ret;
	}

	printk("WIFI_AP enable requested\n");
	return 0;
}

static void wifi_ready_cb(bool wifi_ready)
{
	wifi_ready_status = wifi_ready;
	k_sem_give(&wifi_ready_state_changed_sem);
}

static int wifi_register_ready_callback(void)
{
	struct net_if *iface = net_if_get_first_wifi();
	wifi_ready_callback_t cb = {0};

	if (!iface) {
		return -ENODEV;
	}

	cb.wifi_ready_cb = wifi_ready_cb;
	return register_wifi_ready_callback(cb, iface);
}

static void wifi_ctrl_process_payload(const uint8_t *payload, size_t len)
{
	(void)camera_control_apply(payload, (uint16_t)len);
	ble_control_send_status();
}

static void wifi_ctrl_process_rx_buffer(uint8_t *buf, size_t *len)
{
	while (*len > 0U) {
		if (buf[0] == WIFI_CTRL_FRAME_MAGIC_CMD) {
			size_t frame_len;

			if (*len < 2U) {
				return;
			}

			frame_len = (size_t)buf[1];
			if (frame_len < 1U || frame_len > WIFI_CTRL_FRAME_MAX_PAYLOAD) {
				memmove(buf, buf + 1, *len - 1U);
				(*len)--;
				continue;
			}

			if (*len < frame_len + 2U) {
				return;
			}

			wifi_ctrl_process_payload(buf + 2, frame_len);
			memmove(buf, buf + frame_len + 2U, *len - (frame_len + 2U));
			*len -= (frame_len + 2U);
			continue;
		}

		if (buf[0] == CAMERA_CTRL_GET_STATUS) {
			wifi_ctrl_process_payload(buf, 1U);
			memmove(buf, buf + 1, *len - 1U);
			(*len)--;
			continue;
		}

		if (buf[0] == CAMERA_CTRL_SET_STREAM || buf[0] == CAMERA_CTRL_SET_STREAM_RES) {
			if (*len < 2U) {
				return;
			}

			wifi_ctrl_process_payload(buf, 2U);
			memmove(buf, buf + 2, *len - 2U);
			*len -= 2U;
			continue;
		}

		if (buf[0] == CAMERA_CTRL_SNAPSHOT) {
			size_t raw_len = 1U;

			if (*len >= 2U && camera_profile_by_id(buf[1]) != NULL) {
				raw_len = 2U;
			}
			wifi_ctrl_process_payload(buf, raw_len);
			memmove(buf, buf + raw_len, *len - raw_len);
			*len -= raw_len;
			continue;
		}

		memmove(buf, buf + 1, *len - 1U);
		(*len)--;
	}
}

static void wifi_stream_server_thread_fn(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (1) {
		struct sockaddr_in addr = {0};
		struct sockaddr_in peer = {0};
		socklen_t peer_len = sizeof(peer);
		int listen_fd;

		(void)k_sem_take(&wifi_stream_server_start_sem, K_FOREVER);

		listen_fd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (listen_fd < 0) {
			printk("WIFI_STREAM socket failed (%d)\n", errno);
			k_sleep(K_SECONDS(1));
			k_sem_give(&wifi_stream_server_start_sem);
			continue;
		}

		{
			int opt = 1;
			(void)zsock_setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
		}

		addr.sin_family = AF_INET;
		addr.sin_port = htons(WIFI_STREAM_PORT);
		addr.sin_addr.s_addr = htonl(INADDR_ANY);

		if (zsock_bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
			printk("WIFI_STREAM bind failed (%d)\n", errno);
			(void)zsock_close(listen_fd);
			k_sleep(K_SECONDS(1));
			k_sem_give(&wifi_stream_server_start_sem);
			continue;
		}

		if (zsock_listen(listen_fd, 1) < 0) {
			printk("WIFI_STREAM listen failed (%d)\n", errno);
			(void)zsock_close(listen_fd);
			k_sleep(K_SECONDS(1));
			k_sem_give(&wifi_stream_server_start_sem);
			continue;
		}

		k_mutex_lock(&wifi_stream_lock, K_FOREVER);
		wifi_listen_fd = listen_fd;
		k_mutex_unlock(&wifi_stream_lock);
		printk("WIFI_STREAM listening tcp://192.168.4.1:%d\n", WIFI_STREAM_PORT);

		while (wifi_ap_started) {
			int client_fd = zsock_accept(listen_fd, (struct sockaddr *)&peer, &peer_len);

			if (client_fd < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
					k_sleep(K_MSEC(20));
					continue;
				}

				printk("WIFI_STREAM accept failed (%d)\n", errno);
				break;
			}

			k_mutex_lock(&wifi_stream_lock, K_FOREVER);
			wifi_stream_close_client_locked();
			wifi_client_fd = client_fd;
			k_mutex_unlock(&wifi_stream_lock);
			printk("WIFI_STREAM client connected\n");
		}

		k_mutex_lock(&wifi_stream_lock, K_FOREVER);
		wifi_stream_close_client_locked();
		if (wifi_listen_fd >= 0) {
			(void)zsock_close(wifi_listen_fd);
			wifi_listen_fd = -1;
		}
		k_mutex_unlock(&wifi_stream_lock);

		k_sleep(K_MSEC(200));
		k_sem_give(&wifi_stream_server_start_sem);
	}
}

static void wifi_ctrl_server_thread_fn(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (1) {
		struct sockaddr_in addr = {0};
		int listen_fd;

		(void)k_sem_take(&wifi_ctrl_server_start_sem, K_FOREVER);

		listen_fd = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (listen_fd < 0) {
			printk("WIFI_CTRL socket failed (%d)\n", errno);
			k_sleep(K_SECONDS(1));
			k_sem_give(&wifi_ctrl_server_start_sem);
			continue;
		}

		{
			int opt = 1;
			(void)zsock_setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
		}

		addr.sin_family = AF_INET;
		addr.sin_port = htons(WIFI_CTRL_PORT);
		addr.sin_addr.s_addr = htonl(INADDR_ANY);

		if (zsock_bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
			printk("WIFI_CTRL bind failed (%d)\n", errno);
			(void)zsock_close(listen_fd);
			k_sleep(K_SECONDS(1));
			k_sem_give(&wifi_ctrl_server_start_sem);
			continue;
		}

		if (zsock_listen(listen_fd, 1) < 0) {
			printk("WIFI_CTRL listen failed (%d)\n", errno);
			(void)zsock_close(listen_fd);
			k_sleep(K_SECONDS(1));
			k_sem_give(&wifi_ctrl_server_start_sem);
			continue;
		}

		k_mutex_lock(&wifi_ctrl_lock, K_FOREVER);
		wifi_ctrl_listen_fd = listen_fd;
		k_mutex_unlock(&wifi_ctrl_lock);
		printk("WIFI_CTRL listening tcp://192.168.4.1:%d\n", WIFI_CTRL_PORT);

		while (wifi_ap_started) {
			struct sockaddr_in peer = {0};
			socklen_t peer_len = sizeof(peer);
			int client_fd = zsock_accept(listen_fd, (struct sockaddr *)&peer, &peer_len);

			if (client_fd < 0) {
				if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
					k_sleep(K_MSEC(20));
					continue;
				}

				printk("WIFI_CTRL accept failed (%d)\n", errno);
				break;
			}

			k_mutex_lock(&wifi_ctrl_lock, K_FOREVER);
			wifi_ctrl_close_client_locked();
			wifi_ctrl_client_fd = client_fd;
			k_mutex_unlock(&wifi_ctrl_lock);
			printk("WIFI_CTRL client connected\n");
			ble_control_send_status();

			{
				uint8_t rx[64];
				uint8_t pending[256];
				size_t pending_len = 0U;

				while (wifi_ap_started) {
					ssize_t recvd = zsock_recv(client_fd, rx, sizeof(rx), 0);

					if (recvd < 0) {
						if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
							k_sleep(K_MSEC(10));
							continue;
						}
						printk("WIFI_CTRL recv failed (%d)\n", errno);
						break;
					}

					if (recvd == 0) {
						break;
					}

					if (pending_len >= sizeof(pending)) {
						pending_len = 0U;
					}

					{
						size_t copy_len = MIN((size_t)recvd, sizeof(pending) - pending_len);

						memcpy(pending + pending_len, rx, copy_len);
						pending_len += copy_len;
					}
					wifi_ctrl_process_rx_buffer(pending, &pending_len);
				}
			}

			k_mutex_lock(&wifi_ctrl_lock, K_FOREVER);
			if (wifi_ctrl_client_fd == client_fd) {
				wifi_ctrl_close_client_locked();
			}
			k_mutex_unlock(&wifi_ctrl_lock);
		}

		k_mutex_lock(&wifi_ctrl_lock, K_FOREVER);
		wifi_ctrl_close_client_locked();
		if (wifi_ctrl_listen_fd >= 0) {
			(void)zsock_close(wifi_ctrl_listen_fd);
			wifi_ctrl_listen_fd = -1;
		}
		k_mutex_unlock(&wifi_ctrl_lock);

		k_sleep(K_MSEC(200));
		k_sem_give(&wifi_ctrl_server_start_sem);
	}
}

static void wifi_start_thread_fn(void *arg1, void *arg2, void *arg3)
{
	ARG_UNUSED(arg1);
	ARG_UNUSED(arg2);
	ARG_UNUSED(arg3);

	while (1) {
		(void)k_sem_take(&wifi_ready_state_changed_sem, K_FOREVER);

		if (!wifi_ready_status) {
			printk("WIFI_AP waiting for wifi ready\n");
			continue;
		}

		if (!wifi_ap_started) {
			int ret;

			ret = wifi_set_reg_domain();
			if (ret) {
				k_sleep(K_MSEC(500));
				k_sem_give(&wifi_ready_state_changed_sem);
				continue;
			}

			ret = wifi_configure_ipv4_and_dhcp();
			if (ret) {
				k_sleep(K_MSEC(500));
				k_sem_give(&wifi_ready_state_changed_sem);
				continue;
			}

			ret = wifi_softap_enable();
			if (ret) {
				k_sleep(K_MSEC(500));
				k_sem_give(&wifi_ready_state_changed_sem);
				continue;
			}
		}
	}
}

static int wifi_init(void)
{
	int ret;

	net_mgmt_init_event_callback(&wifi_sap_mgmt_cb, wifi_mgmt_event_handler, WIFI_AP_MGMT_EVENTS);
	net_mgmt_add_event_callback(&wifi_sap_mgmt_cb);

	ret = wifi_register_ready_callback();
	if (ret) {
		printk("WIFI_AP wifi_ready callback register failed (%d)\n", ret);
		return ret;
	}

	(void)k_thread_create(&wifi_stream_thread, wifi_stream_thread_stack,
			      K_THREAD_STACK_SIZEOF(wifi_stream_thread_stack), wifi_stream_server_thread_fn,
			      NULL, NULL, NULL, K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1), 0, K_NO_WAIT);

	(void)k_thread_create(&wifi_ctrl_thread, wifi_ctrl_thread_stack,
			      K_THREAD_STACK_SIZEOF(wifi_ctrl_thread_stack), wifi_ctrl_server_thread_fn,
			      NULL, NULL, NULL, K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1), 0, K_NO_WAIT);

	(void)k_thread_create(&wifi_start_thread, wifi_start_thread_stack,
			      K_THREAD_STACK_SIZEOF(wifi_start_thread_stack), wifi_start_thread_fn,
			      NULL, NULL, NULL, K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1), 0, K_NO_WAIT);

	printk("WIFI_AP init complete\n");
	return 0;
}

static void ble_link_tune_work_handler(struct k_work *work)
{
	struct bt_conn *conn = ble_get_conn_ref();
	int ret;

	ARG_UNUSED(work);
	if (conn == NULL) {
		return;
	}

	ret = bt_conn_le_param_update(conn, &preferred_conn_param);
	if (ret) {
		printk("BLE_CONN param update request failed (%d)\n", ret);
	}

	ret = bt_conn_le_phy_update(conn, BT_CONN_LE_PHY_PARAM_2M);
	if (ret) {
		printk("BLE_PHY update request failed (%d)\n", ret);
	}

	ret = bt_conn_le_data_len_update(conn, BT_LE_DATA_LEN_PARAM_MAX);
	if (ret) {
		printk("BLE_DLE update request failed (%d)\n", ret);
	}

	bt_conn_unref(conn);
}

static void ble_connected(struct bt_conn *conn, uint8_t err)
{
	struct bt_conn *existing;

	if (err) {
		printk("BLE_CONN failed (0x%02x)\n", err);
		return;
	}

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	existing = ble_conn;
	if (existing == NULL) {
		ble_conn = bt_conn_ref(conn);
		ble_data_notify_enabled = false;
		ble_ctrl_notify_enabled = false;
	}
	k_mutex_unlock(&ble_state_lock);

	if (existing != NULL) {
		printk("BLE_CONN secondary connection rejected\n");
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	printk("BLE_CONN connected\n");
	(void)k_work_schedule(&ble_link_tune_work, K_MSEC(400));
	ble_control_send_status();
}

static void ble_disconnected(struct bt_conn *conn, uint8_t reason)
{
	struct bt_conn *to_unref = NULL;

	k_mutex_lock(&ble_state_lock, K_FOREVER);
	if (ble_conn == conn) {
		to_unref = ble_conn;
		ble_conn = NULL;
		ble_data_notify_enabled = false;
		ble_ctrl_notify_enabled = false;
	}
	k_mutex_unlock(&ble_state_lock);

	printk("BLE_CONN disconnected reason=0x%02x\n", reason);

	if (to_unref != NULL) {
		bt_conn_unref(to_unref);
	}

	(void)k_work_cancel_delayable(&ble_link_tune_work);
	(void)ble_start_advertising();
}

static void ble_le_param_updated(struct bt_conn *conn, uint16_t interval, uint16_t latency, uint16_t timeout)
{
	ARG_UNUSED(conn);
	printk("BLE_CONN interval=%u latency=%u timeout=%u\n", interval, latency, timeout);
}

static void ble_le_phy_updated(struct bt_conn *conn, struct bt_conn_le_phy_info *param)
{
	ARG_UNUSED(conn);
	printk("BLE_PHY tx=%s rx=%s\n", phy_to_str(param->tx_phy), phy_to_str(param->rx_phy));
}

static void ble_le_data_len_updated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
	ARG_UNUSED(conn);
	printk("BLE_DLE tx=%u/%u rx=%u/%u\n",
	       info->tx_max_len, info->tx_max_time, info->rx_max_len, info->rx_max_time);
}

BT_CONN_CB_DEFINE(ble_conn_callbacks) = {
	.connected = ble_connected,
	.disconnected = ble_disconnected,
	.le_param_updated = ble_le_param_updated,
	.le_phy_updated = ble_le_phy_updated,
	.le_data_len_updated = ble_le_data_len_updated,
};

static int ble_init(void)
{
	int ret;

	k_work_init_delayable(&ble_link_tune_work, ble_link_tune_work_handler);

	for (size_t i = 0; i < ARRAY_SIZE(ble_tx_pool); i++) {
		k_fifo_put(&ble_tx_free_fifo, &ble_tx_pool[i]);
	}

	ret = bt_enable(NULL);
	if (ret) {
		printk("bt_enable failed (%d)\n", ret);
		return ret;
	}

	printk("BLE ready\n");
	return ble_start_advertising();
}

int main(void)
{
	const struct device *video = DEVICE_DT_GET(CAMERA_NODE);
	uint32_t frame_id = 0;
	int ret;

	if (!device_is_ready(video)) {
		printk("Video device not ready: %s\n", video->name);
		return -ENODEV;
	}

	ret = ble_init();
	if (ret) {
		printk("BLE init failed (%d)\n", ret);
		return ret;
	}

	ret = wifi_init();
	if (ret) {
		printk("WIFI_AP init failed (%d)\n", ret);
	}

	printk("CAMERA_BOOT %s\n", video->name);

	while (1) {
		bool do_capture = false;
		bool capture_is_snapshot = false;
		uint8_t capture_resolution_id = stream_resolution_id;
		bool stream_enabled_now = false;
		uint8_t stream_res_now = stream_resolution_id;
		const struct camera_profile *profile;

		if (!camera_transport_active()) {
			(void)camera_pipeline_stop(video);
			k_sleep(K_MSEC(120));
			continue;
		}

		k_mutex_lock(&camera_ctrl_lock, K_FOREVER);
		stream_enabled_now = stream_enabled;
		stream_res_now = stream_resolution_id;
		if (snapshot_pending) {
			capture_is_snapshot = true;
			do_capture = true;
			capture_resolution_id = snapshot_resolution_id;
			snapshot_pending = false;
		} else if (stream_enabled_now) {
			do_capture = true;
			capture_resolution_id = stream_res_now;
		}
		k_mutex_unlock(&camera_ctrl_lock);

		if (!do_capture) {
			(void)camera_pipeline_stop(video);
			k_sleep(K_MSEC(40));
			continue;
		}

		profile = camera_profile_by_id(capture_resolution_id);
		if (profile == NULL) {
			k_mutex_lock(&camera_ctrl_lock, K_FOREVER);
			last_control_rc = CAMERA_RC_BAD_VALUE;
			k_mutex_unlock(&camera_ctrl_lock);
			ble_control_send_status();
			k_sleep(K_MSEC(100));
			continue;
		}

		ret = capture_single_jpeg(video, profile, capture_is_snapshot);
		k_mutex_lock(&camera_ctrl_lock, K_FOREVER);
		if (ret == 0) {
			last_control_rc = CAMERA_RC_OK;
		} else {
			uint32_t err_code = (ret < 0) ? (uint32_t)(-ret) : (uint32_t)ret;
			last_control_rc = (uint8_t)MIN(err_code, 0xFFU);
		}
		k_mutex_unlock(&camera_ctrl_lock);

		printk("FRAME id=%u ret=%d res=%s mode=%s\n", frame_id++, ret, camera_profile_name(profile->resolution_id),
		       capture_is_snapshot ? "snapshot" : "stream");

		if (capture_is_snapshot || ret != 0) {
			ble_control_send_status();
		}

		k_mutex_lock(&camera_ctrl_lock, K_FOREVER);
		stream_enabled_now = stream_enabled;
		stream_res_now = stream_resolution_id;
		k_mutex_unlock(&camera_ctrl_lock);

		if (ret == 0) {
			if (!stream_enabled_now) {
				(void)camera_pipeline_stop(video);
			} else if (stream_res_now != capture_resolution_id) {
				(void)camera_pipeline_stop(video);
			} else if (capture_is_snapshot) {
				/* Snapshot completed while streaming; keep stream pipeline deterministic. */
				(void)camera_pipeline_stop(video);
			}
		}

		k_sleep(K_MSEC(ret ? 250 : 40));
	}
}
