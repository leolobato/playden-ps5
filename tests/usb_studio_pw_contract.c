/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Builds the pinned prospero-win pw_usb_hid.c on the host so usb_studio_hid can compare
 * USB Studio's passthrough check with the rules the console actually runs. */
#include <stdint.h>
#include <string.h>

int sceSysmoduleGetModuleHandleInternal(uint32_t id, int32_t *module)
{
    (void)id;
    *module = -1;
    return -1;
}

int sceKernelDlsym(int32_t module, const char *name, void **address)
{
    (void)module;
    (void)name;
    *address = NULL;
    return -1;
}

#include "wine/ps5/input/pw_usb_hid.c"

/* find_interface() keeps the descriptor only when it fits, then calls reports(). */
int pw_contract_reports(const uint8_t *descriptor, unsigned length, unsigned packet_size, uint16_t vid,
                        uint16_t pid)
{
    static PwUsbHid hid;
    memset(&hid, 0, sizeof(hid));
    hid.vid = vid;
    hid.pid = pid;
    if (!length || length > sizeof(hid.descriptor) || !packet_size || packet_size > PW_USB_PACKET_MAX)
        return 0;
    memcpy(hid.descriptor, descriptor, length);
    hid.length = (uint16_t)length;
    hid.packet_size = (uint16_t)packet_size;
    return reports(&hid) == NULL;
}
