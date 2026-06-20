/*
 * airplane-ctl — Sends a Darwin notification to trigger the AirplaneToggle
 * tweak running inside SpringBoard.
 *
 * Usage: airplane-ctl on|off|toggle
 */
#include <notify.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char *argv[]) {
    if (argc < 2 || (strcmp(argv[1], "on") && strcmp(argv[1], "off") && strcmp(argv[1], "toggle"))) {
        fprintf(stderr, "usage: airplane-ctl on|off|toggle\n");
        return 1;
    }
    char name[64];
    snprintf(name, sizeof(name), "com.mobproxy.airplane.%s", argv[1]);
    uint32_t r = notify_post(name);
    if (r != 0) {
        fprintf(stderr, "notify_post failed: %u\n", r);
        return 1;
    }
    fprintf(stderr, "sent: %s\n", name);
    return 0;
}
