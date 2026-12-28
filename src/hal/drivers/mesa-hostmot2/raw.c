//
//    Copyright (C) 2007-2008 Sebastian Kuzminsky
//
//    This program is free software; you can redistribute it and/or modify
//    it under the terms of the GNU General Public License as published by
//    the Free Software Foundation; either version 2 of the License, or
//    (at your option) any later version.
//
//    This program is distributed in the hope that it will be useful,
//    but WITHOUT ANY WARRANTY; without even the implied warranty of
//    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//    GNU General Public License for more details.
//
//    You should have received a copy of the GNU General Public License
//    along with this program; if not, write to the Free Software
//    Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
//

#include <rtapi.h>
#include <rtapi_string.h>

#include <hal.h>

#include "hostmot2.h"


int hm2_raw_setup(hostmot2_t *hm2) {
    int r;

    if (hm2->config.enable_raw == 0) {
        return 0;
    }


    hm2->raw = hal_malloc(sizeof(*hm2->raw));
    if (hm2->raw == NULL) {
        HM2_ERR("out of memory!\n");
        hm2->config.enable_raw = 0;
        return -ENOMEM;
    }

    r = hal_pin_new_uint(hm2->llio->comp_id, HAL_IN, &(hm2->raw->hal.pin.read_address),
                         0, "%s.raw.read_address", hm2->llio->name);
    if (r < 0) {
        HM2_ERR("error %d adding pin '%s.raw.read_address', aborting\n", r, hm2->llio->name);
        return -EINVAL;
    }

    r = hal_pin_new_uint(hm2->llio->comp_id, HAL_OUT, &(hm2->raw->hal.pin.read_data),
                         0, "%s.raw.read_data", hm2->llio->name);
    if (r < 0) {
        HM2_ERR("error %d adding pin '%s.raw.read_data', aborting\n", r, hm2->llio->name);
        return -EINVAL;
    }

    r = hal_pin_new_uint(hm2->llio->comp_id, HAL_IN, &(hm2->raw->hal.pin.write_address),
                         0, "%s.raw.write_address", hm2->llio->name);
    if (r < 0) {
        HM2_ERR("error %d adding pin '%s.raw.write_address', aborting\n", r, hm2->llio->name);
        return -EINVAL;
    }

    r = hal_pin_new_uint(hm2->llio->comp_id, HAL_IN, &(hm2->raw->hal.pin.write_data),
                         0, "%s.raw.write_data", hm2->llio->name);
    if (r < 0) {
        HM2_ERR("error %d adding pin '%s.raw.write_data', aborting\n", r, hm2->llio->name);
        return -EINVAL;
    }

    r = hal_pin_new_bool(hm2->llio->comp_id, HAL_IO, &(hm2->raw->hal.pin.write_strobe),
                         0, "%s.raw.write_strobe", hm2->llio->name);
    if (r < 0) {
        HM2_ERR("error %d adding pin '%s.raw.write_strobe', aborting\n", r, hm2->llio->name);
        return -EINVAL;
    }

    r = hal_pin_new_bool(hm2->llio->comp_id, HAL_IN, &(hm2->raw->hal.pin.write_queued),
                         0, "%s.raw.write_queued", hm2->llio->name);
    if (r < 0) {
        HM2_ERR("error %d adding pin '%s.raw.write_queued', aborting\n", r, hm2->llio->name);
        return -EINVAL;
    }

    r = hal_pin_new_bool(hm2->llio->comp_id, HAL_IO, &(hm2->raw->hal.pin.dump_state),
                         0, "%s.raw.dump_state", hm2->llio->name);
    if (r < 0) {
        HM2_ERR("error %d adding pin '%s.raw.dump_state', aborting\n", r, hm2->llio->name);
        return -EINVAL;
    }

    return 0;
}

void hm2_raw_queue_read(hostmot2_t *hm2) {
    if (hm2->config.enable_raw == 0) return;

    // The previous read should be resolved when we get here.
    // Update the pin with the previous round's value.
    hal_set_uint(hm2->raw->hal.pin.read_data, hm2->raw->valread);

    // If we can queue the read, do so
    int (*readfn)(hm2_lowlevel_io_t *, rtapi_u32, void *, int);
    readfn = hm2->llio->queue_read ? hm2->llio->queue_read : hm2->llio->read;

    rtapi_u32 addr = hal_get_uint(hm2->raw->hal.pin.read_address) & 0xffff;

    // The storage location for the read value is located in the
    // persistent storage of the hm2_raw_t structure.
    readfn(hm2->llio, addr, &hm2->raw->valread, sizeof(hm2->raw->valread));

    if (hal_get_bool(hm2->raw->hal.pin.dump_state)) {
        hm2_print_modules(hm2);
        hal_set_bool(hm2->raw->hal.pin.dump_state, 0);
    }
}

void hm2_raw_write(hostmot2_t *hm2) {
    if (hm2->config.enable_raw == 0) return;
    if (!hal_get_bool(hm2->raw->hal.pin.write_strobe)) return;

    // If we can queue the write, do so
    int (*writefn)(hm2_lowlevel_io_t *, rtapi_u32, const void *, int);
    int queue = hal_get_bool(hm2->raw->hal.pin.write_queued);
    writefn = queue && hm2->llio->queue_write ? hm2->llio->queue_write : hm2->llio->write;

    rtapi_u32 addr = hal_get_uint(hm2->raw->hal.pin.write_address) & 0xffff;

    // The value to write is located in the persistent storage of the
    // hm2_raw_t structure.
    hm2->raw->valwrite = (rtapi_u32)hal_get_uint(hm2->raw->hal.pin.write_data);
    writefn(hm2->llio, addr, &hm2->raw->valwrite, sizeof(hm2->raw->valwrite));

    // Reset the strobe
    hal_set_bool(hm2->raw->hal.pin.write_strobe, 0);
}

