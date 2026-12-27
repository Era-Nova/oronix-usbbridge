/*
 * oronix-usb-tools - Multi-call static binary combining:
 *   - oronix-usb        (termux-usb compatible CLI over usb.sock)
 *   - oronix-usb-serial (USB-to-Serial RFC2217 / PTY / --vtty-daemon engine)
 *   - oronix-usb-flash  (USB Mass Storage SCSI/BOT inspector, reader & flasher)
 *
 * Dispatches on basename(argv[0]), or on argv[1] when invoked as
 * `oronix-usb-tools <applet> [args...]`.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>

#define ORONIX_USB_TOOLS_VERSION "1.1.0"

extern int oronix_usb_main(int argc, char **argv);
extern int oronix_usb_serial_main(int argc, char **argv);
extern int oronix_usb_flash_main(int argc, char **argv);

static const char *base_name(const char *path) {
    if (!path) return "";
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static void print_multicall_usage(FILE *out) {
    fprintf(out,
        "Usage:\n"
        "  oronix-usb-tools <applet> [args...]\n"
        "  <applet> [args...]   (when invoked via symlink)\n"
        "\n"
        "Applets:\n"
        "  oronix-usb        (alias: usb)\n"
        "  oronix-usb-serial (alias: usb-serial, serial)\n"
        "  oronix-usb-flash  (alias: usb-flash, flash)\n"
        "\n"
        "Options:\n"
        "  -h, --help        Show this help\n"
        "  -V, --version     Show version\n");
}

int main(int argc, char **argv) {
    const char *prog = (argc > 0 && argv[0]) ? base_name(argv[0]) : "";

    if (strcmp(prog, "oronix-usb") == 0) {
        return oronix_usb_main(argc, argv);
    }
    if (strcmp(prog, "oronix-usb-serial") == 0) {
        return oronix_usb_serial_main(argc, argv);
    }
    if (strcmp(prog, "oronix-usb-flash") == 0) {
        return oronix_usb_flash_main(argc, argv);
    }

    if (argc < 2) {
        print_multicall_usage(stderr);
        return 2;
    }

    const char *applet = argv[1];
    if (strcmp(applet, "-h") == 0 || strcmp(applet, "--help") == 0) {
        print_multicall_usage(stdout);
        return 0;
    }
    if (strcmp(applet, "-V") == 0 || strcmp(applet, "--version") == 0) {
        printf("oronix-usb-tools %s (applets: oronix-usb, oronix-usb-serial, oronix-usb-flash)\n",
               ORONIX_USB_TOOLS_VERSION);
        return 0;
    }
    if (strcmp(applet, "oronix-usb") == 0 || strcmp(applet, "usb") == 0) {
        return oronix_usb_main(argc - 1, argv + 1);
    }
    if (strcmp(applet, "oronix-usb-serial") == 0 ||
        strcmp(applet, "usb-serial") == 0 ||
        strcmp(applet, "serial") == 0) {
        return oronix_usb_serial_main(argc - 1, argv + 1);
    }
    if (strcmp(applet, "oronix-usb-flash") == 0 ||
        strcmp(applet, "usb-flash") == 0 ||
        strcmp(applet, "flash") == 0) {
        return oronix_usb_flash_main(argc - 1, argv + 1);
    }

    fprintf(stderr, "oronix-usb-tools: unknown applet '%s'\n", applet);
    print_multicall_usage(stderr);
    return 2;
}
