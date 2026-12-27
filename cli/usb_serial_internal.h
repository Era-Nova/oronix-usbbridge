#ifndef ORONIX_USB_SERIAL_INTERNAL_H
#define ORONIX_USB_SERIAL_INTERNAL_H

/*
 * Private internal contract shared between:
 *   - cli/oronix-usb-serial.c (5-chipset descriptor/control/RFC2217/PTY CLI)
 *   - cli/vtty_daemon.c       (single-threaded async URB --vtty-daemon engine)
 *   - cli/test_vtty_daemon.c  (unit & E2E tests)
 */

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ORONIX_USB_SERIAL_VERSION "1.1.0"

#define USB_DESC_DEVICE          0x01U
#define USB_DESC_CONFIG          0x02U
#define USB_DESC_INTERFACE       0x04U
#define USB_DESC_ENDPOINT        0x05U
#define USB_DESC_CS_INTERFACE    0x24U

#define USB_CLASS_COMM           0x02U
#define USB_SUBCLASS_ACM         0x02U
#define USB_CLASS_CDC_DATA       0x0AU

#define USB_MAX_DESC_BYTES       16384U
#define USB_MAX_INTERFACES       32U
#define USB_CTRL_TIMEOUT_MS      2000U
#define USB_BULK_IN_TIMEOUT_MS   50U
#define USB_BULK_OUT_TIMEOUT_MS  2000U
#define USB_BULK_BUF_SIZE        4096U

#define SERIAL_PURGE_RX          1U
#define SERIAL_PURGE_TX          2U
#define SERIAL_PURGE_BOTH        3U

enum serial_driver_type {
    DRV_AUTO = 0,
    DRV_CDC,
    DRV_CH340,
    DRV_CP210X,
    DRV_FTDI,
    DRV_PL2303
};

enum serial_parity {
    PARITY_NONE  = 0,
    PARITY_ODD   = 1,
    PARITY_EVEN  = 2,
    PARITY_MARK  = 3,
    PARITY_SPACE = 4
};

enum serial_stop_bits {
    STOP_1   = 1,
    STOP_2   = 2,
    STOP_1_5 = 3
};

struct serial_line_cfg {
    uint32_t baud;
    uint8_t  data_bits;
    uint8_t  parity;
    uint8_t  stop_bits;
    bool     dtr;
    bool     rts;
};

struct usb_iface_info {
    uint8_t  iface_num;
    uint8_t  iface_class;
    uint8_t  iface_subclass;
    uint8_t  iface_protocol;
    uint8_t  bulk_in_ep;
    uint16_t bulk_in_mps;
    uint8_t  bulk_out_ep;
    uint16_t bulk_out_mps;
    uint8_t  int_in_ep;
    int      cdc_union_data_iface;
};

struct usb_parsed_desc {
    uint16_t vid;
    uint16_t pid;
    uint16_t bcd_device;
    uint8_t  dev_class;
    uint8_t  dev_subclass;
    uint8_t  dev_protocol;
    uint8_t  config_value;
    size_t   num_ifaces;
    struct usb_iface_info ifaces[USB_MAX_INTERFACES];
};

struct usb_serial_device_cfg {
    enum serial_driver_type driver;
    uint16_t vid;
    uint16_t pid;
    int      ctrl_iface;
    int      data_iface;
    uint8_t  bulk_in_ep;
    uint16_t bulk_in_mps;
    uint8_t  bulk_out_ep;
    uint16_t bulk_out_mps;
    bool     ftdi_multi_channel;
    bool     pl2303_is_hxn;
};

struct usb_transport {
    void *ctx;
    int (*control_transfer)(void *ctx, uint8_t bmRequestType, uint8_t bRequest,
                            uint16_t wValue, uint16_t wIndex,
                            void *data, uint16_t wLength, unsigned int timeout_ms);
    int (*bulk_transfer)(void *ctx, uint8_t ep, void *data, int length,
                         unsigned int timeout_ms);
    int (*clear_halt)(void *ctx, uint8_t ep);
    int (*disconnect_and_claim)(void *ctx, int iface);
    int (*release_interface)(void *ctx, int iface);
};

struct usb_serial_handle {
    struct usb_transport transport;
    struct usb_serial_device_cfg dev;
    struct serial_line_cfg line;
    pthread_mutex_t io_mu;
    bool claimed_ctrl;
    bool claimed_data;
};

struct usbfs_ctx {
    int fd;
};

struct vtty_usb_backend {
    void *ctx;
    int (*open_dev)(void *ctx, uint16_t bus, uint16_t dev,
                    const struct usb_serial_device_cfg *cfg,
                    void **out_dev_ctx, int *out_poll_fd, short *out_poll_events);
    void (*close_dev)(void *ctx, void *dev_ctx);
    void (*fill_transport)(void *ctx, void *dev_ctx, struct usb_transport *t);
    int (*submit_rx)(void *ctx, void *dev_ctx, uint8_t ep, uint8_t *buf, size_t len, void *tag);
    int (*submit_tx)(void *ctx, void *dev_ctx, uint8_t ep, const uint8_t *buf, size_t len, void *tag);
    int (*discard_all)(void *ctx, void *dev_ctx);
    int (*reap_urb)(void *ctx, void *dev_ctx, void **out_tag, int *out_status, size_t *out_actual_len);
    int (*get_modem_status)(void *ctx, void *dev_ctx, uint32_t *bits_out);
};

struct vtty_daemon_opts {
    const char *vtty_dir;
    const char *usb_sock_path;      /* NULL or "" disables usb.sock subscription */
    const char *sys_usb_dir;        /* default "/sys/bus/usb/devices" */
    const char *sys_usb_link_base;  /* default "/sys/devices/virtual/usb" */
    const char *dev_root;           /* default "/dev" (injectable for tests) */
    uint64_t    grace_ms;           /* 0 => 10000 ms */
    uint64_t    rescan_ms;          /* 0 => 200 ms */
    const struct vtty_usb_backend *backend; /* NULL => real Linux usbfs backend */
    volatile int *ext_stop;         /* optional external stop flag for tests */
    volatile int *ready_flag;       /* optional flag set to 1 once sockets + initial scan ready */
    volatile uint64_t *poll_wakeups_out; /* optional counter incremented per poll() return */
};

/* Shared stop signal flag & utility helpers defined in cli/oronix-usb-serial.c */
extern volatile sig_atomic_t g_stop_signal;

void sleep_ms(unsigned int ms);
bool parse_u32_range(const char *s, uint32_t min_v, uint32_t max_v, uint32_t *out);
bool is_usb_fatal_err(int err);

/* Shared USB descriptor parser & 5-chipset serial protocol operations */
int usb_parse_descriptors(const uint8_t *buf, size_t len, struct usb_parsed_desc *out);
int usb_serial_probe_device(
    const struct usb_parsed_desc *desc,
    enum serial_driver_type forced_drv,
    int forced_iface,
    struct usb_serial_device_cfg *out);
size_t ftdi_strip_status_headers(
    const uint8_t *in,
    size_t in_len,
    size_t packet_size,
    uint8_t *out,
    size_t out_cap);

int serial_init_device(struct usb_serial_handle *h);
void serial_close_device(struct usb_serial_handle *h);
int serial_set_line_coding(struct usb_serial_handle *h, const struct serial_line_cfg *cfg);
int serial_set_modem_ctrl(struct usb_serial_handle *h, bool dtr, bool rts);
int serial_set_break(struct usb_serial_handle *h, bool on);
int serial_purge(struct usb_serial_handle *h, uint8_t mask);
struct usb_transport make_usbfs_transport(struct usbfs_ctx *ctx);

/* Virtual TTY daemon entrypoint defined in cli/vtty_daemon.c */
int run_vtty_daemon(const struct vtty_daemon_opts *opts);

#endif /* ORONIX_USB_SERIAL_INTERNAL_H */
