/* uinput-devices: a relative mouse and a clickpad touchpad, made with uinput
 * for test/inputprefs-gate.sh (QA VM, as root), kept until killed. */
#include <fcntl.h>
#include <linux/uinput.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int make(const char *name, int touchpad)
{
    struct uinput_user_dev d;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) { perror("/dev/uinput"); return -1; }
    memset(&d, 0, sizeof(d));
    snprintf(d.name, sizeof(d.name), "%s", name);
    d.id.bustype = BUS_USB; d.id.vendor = 0x1234; d.id.product = touchpad ? 0x5678 : 0x5679; d.id.version = 1;
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
    if (!touchpad) {
        ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
        ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE);
        ioctl(fd, UI_SET_EVBIT, EV_REL);
        ioctl(fd, UI_SET_RELBIT, REL_X);
        ioctl(fd, UI_SET_RELBIT, REL_Y);
        ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
    } else {
        int codes[] = { BTN_TOUCH, BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP };
        unsigned i;
        for (i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) ioctl(fd, UI_SET_KEYBIT, codes[i]);
        ioctl(fd, UI_SET_EVBIT, EV_ABS);
        ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_POINTER);
        ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_BUTTONPAD);
        int axes[] = { ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID };
        for (i = 0; i < sizeof(axes) / sizeof(axes[0]); i++) ioctl(fd, UI_SET_ABSBIT, axes[i]);
        d.absmax[ABS_X] = d.absmax[ABS_MT_POSITION_X] = 3000;
        d.absmax[ABS_Y] = d.absmax[ABS_MT_POSITION_Y] = 2000;
        d.absmax[ABS_MT_SLOT] = 4; d.absmax[ABS_MT_TRACKING_ID] = 65535;
    }
    if (write(fd, &d, sizeof(d)) != sizeof(d)) { perror("setup"); return -1; }
    if (touchpad) {
        /* resolutions (libinput sizes a touchpad by them) */
        int axes[] = { ABS_X, ABS_Y, ABS_MT_POSITION_X, ABS_MT_POSITION_Y };
        unsigned i;
        for (i = 0; i < 4; i++) {
            struct uinput_abs_setup a;
            memset(&a, 0, sizeof(a));
            a.code = axes[i];
            a.absinfo.maximum = (axes[i] == ABS_X || axes[i] == ABS_MT_POSITION_X) ? 3000 : 2000;
            a.absinfo.resolution = 30;
            ioctl(fd, UI_ABS_SETUP, &a);
        }
    }
    if (ioctl(fd, UI_DEV_CREATE) < 0) { perror("create"); return -1; }
    return fd;
}

int main(void)
{
    if (make("SG Gate Mouse", 0) < 0 || make("SG Gate Touchpad", 1) < 0) return 1;
    printf("ready\n"); fflush(stdout);
    pause();
    return 0;
}
