// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "package.h"
#include <hidapi.h>
#include <cstring>

namespace usb {
// Windows can split a receiver into separate paths. A shared VID/PID is deliberately
// conservative here: vendor input is optional and its semantics are unknown.
inline bool selectable(const hid_device_info* list, const hid_device_info* target, bool vendor) {
    if (!target || !target->path || target->bus_type != HID_API_BUS_USB ||
        (target->vendor_id == 0x05ac && target->product_id == 0) ||
        !eligible(target->usage_page, target->usage, vendor))
        return false;
    for (auto* h = list; h; h = h->next) {
        bool same = h->path && !std::strcmp(h->path, target->path);
        bool relatedVendor = target->usage_page >= 0xff00 && target->vendor_id == h->vendor_id &&
                             target->product_id == h->product_id;
        if ((same || relatedVendor) && blocksPath(h->usage_page, h->usage, vendor))
            return false;
    }
    return true;
}
inline bool confirmCollection(const hid_device_info* list, const QByteArray& path, const Session& s,
                              bool vendor) {
    for (auto* h = list; h; h = h->next) {
        if (h->path && path == h->path && s.vid == h->vendor_id && s.pid == h->product_id &&
            s.interfaceNumber == h->interface_number && s.page == h->usage_page &&
            s.usage == h->usage)
            return selectable(list, h, vendor);
    }
    return false;
}
} // namespace usb
