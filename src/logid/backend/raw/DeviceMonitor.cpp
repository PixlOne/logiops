/*
 * Copyright 2019-2023 PixlOne
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include <backend/raw/DeviceMonitor.h>
#include <backend/raw/IOMonitor.h>
#include <backend/raw/RawDevice.h>
#include <backend/hidpp/Device.h>
#include <backend/Error.h>
#include <util/task.h>
#include <util/log.h>
#include <algorithm>
#include <system_error>

extern "C"
{
#include <libudev.h>
}

using namespace logid;
using namespace logid::backend::raw;

DeviceMonitor::DeviceMonitor() : _io_monitor(std::make_shared<IOMonitor>()),
                                 _ready(false) {
    int ret;
    _udev_context = udev_new();
    if (!_udev_context)
        throw std::runtime_error("udev_new failed");

    _udev_monitor = udev_monitor_new_from_netlink(_udev_context,
                                                  "udev");
    if (!_udev_monitor) {
        if (_udev_context)
            udev_unref(_udev_context);
        throw std::runtime_error("udev_monitor_new_from_netlink failed");
    }

    ret = udev_monitor_filter_add_match_subsystem_devtype(
            _udev_monitor, "hidraw", nullptr);
    if (0 != ret) {
        if (_udev_monitor)
            udev_monitor_unref(_udev_monitor);
        if (_udev_context)
            udev_unref(_udev_context);
        throw std::system_error(
                -ret, std::system_category(),
                "udev_monitor_filter_add_match_subsystem_devtype");
    }

    ret = udev_monitor_enable_receiving(_udev_monitor);
    if (0 != ret) {
        if (_udev_monitor)
            udev_monitor_unref(_udev_monitor);
        if (_udev_context)
            udev_unref(_udev_context);
        throw std::system_error(-ret, std::system_category(),
                                "udev_monitor_enable_receiving");
    }

    _fd = udev_monitor_get_fd(_udev_monitor);
}

DeviceMonitor::~DeviceMonitor() {
    if (_ready)
        _io_monitor->remove(_fd);

    if (_udev_monitor)
        udev_monitor_unref(_udev_monitor);
    if (_udev_context)
        udev_unref(_udev_context);
}

void DeviceMonitor::ready() {
    if (_ready)
        return;
    _ready = true;

    _io_monitor->add(_fd, {
            [self_weak = _self]() {
                if (auto self = self_weak.lock()) {
                    struct udev_device* device = udev_monitor_receive_device(self->_udev_monitor);
                    std::string action = udev_device_get_action(device);
                    std::string dev_node = udev_device_get_devnode(device);

                    if (action == "add")
                        run_task([self_weak, dev_node]() {
                            if (auto self = self_weak.lock())
                                self->_addHandler(dev_node);
                        });
                    else if (action == "remove")
                        run_task([self_weak, dev_node]() {
                            if (auto self = self_weak.lock())
                                self->_removeHandler(dev_node);
                        });

                    udev_device_unref(device);
                }
            },
            []() {
                throw std::runtime_error("udev hangup");
            },
            []() {
                throw std::runtime_error("udev error");
            }
    });
}

void DeviceMonitor::enumerate() {
    int ret;
    struct udev_enumerate* udev_enum = udev_enumerate_new(_udev_context);
    ret = udev_enumerate_add_match_subsystem(udev_enum, "hidraw");
    if (0 != ret)
        throw std::system_error(-ret, std::system_category(),
                                "udev_enumerate_add_match_subsystem");

    ret = udev_enumerate_scan_devices(udev_enum);
    if (0 != ret)
        throw std::system_error(-ret, std::system_category(),
                                "udev_enumerate_scan_devices");

    struct udev_list_entry* udev_enum_entry;
    udev_list_entry_foreach(udev_enum_entry,
                            udev_enumerate_get_list_entry(udev_enum)) {
        const char* name = udev_list_entry_get_name(udev_enum_entry);

        struct udev_device* device = udev_device_new_from_syspath(_udev_context, name);
        if (device) {
            const char* dev_node_cstr = udev_device_get_devnode(device);
            if (dev_node_cstr) {
                const std::string dev_node {dev_node_cstr};
                udev_device_unref(device);

                _addHandler(dev_node);
            } else {
                udev_device_unref(device);
            }
        }
    }

    udev_enumerate_unref(udev_enum);
}

void DeviceMonitor::_addHandler(const std::string& device) {
    uint64_t generation;
    {
        std::lock_guard<std::mutex> lock(_pending_lock);
        generation = ++_next_generation;
        _pending[device] = generation;
    }
    _tryAdd(device, generation, 0);
}

std::shared_ptr<std::mutex> DeviceMonitor::_nodeLock(const std::string& device) {
    std::lock_guard<std::mutex> lock(_pending_lock);
    auto& node_lock = _node_locks[device];
    if (!node_lock)
        node_lock = std::make_shared<std::mutex>();
    return node_lock;
}

bool DeviceMonitor::_isCurrent(const std::string& device, uint64_t generation) {
    std::lock_guard<std::mutex> lock(_pending_lock);
    auto it = _pending.find(device);
    return it != _pending.end() && it->second == generation;
}

void DeviceMonitor::_tryAdd(const std::string& device, uint64_t generation, int tries) {
    auto node_lock = _nodeLock(device);
    std::lock_guard<std::mutex> node_guard(*node_lock);

    if (!_isCurrent(device, generation))
        return;

    try {
        auto supported_reports = backend::hidpp::getSupportedReports(
                RawDevice::getReportDescriptor(device));
        if (supported_reports)
            addDevice(device);
        else
            logPrintf(DEBUG, "Unsupported device %s ignored", device.c_str());
    } catch (backend::DeviceNotReady& e) {
        /* Do exponential backoff for 2^tries * backoff ms, up to the maximum. */
        std::chrono::milliseconds wait(std::min(
                (1 << std::min(tries, 15)) * ready_backoff, max_ready_backoff));

        if (tries + 1 == max_tries)
            logPrintf(WARN, "Device %s not ready after %d tries, retrying every %ds "
                            "until it is.", device.c_str(), max_tries, max_ready_backoff / 1000);
        else
            logPrintf(DEBUG, "Failed to add device %s on try %d, backing off for %dms",
                      device.c_str(), tries + 1, wait.count());

        run_task_after([self_weak = _self, device, generation, tries]() {
            if (auto self = self_weak.lock())
                self->_tryAdd(device, generation, tries + 1);
        }, wait);
        return;
    } catch (std::exception& e) {
        logPrintf(WARN, "Error adding device %s: %s", device.c_str(), e.what());
    }

    /* Added (or not a device to add): later retries of this add stop. */
    std::lock_guard<std::mutex> lock(_pending_lock);
    auto it = _pending.find(device);
    if (it != _pending.end() && it->second == generation)
        _pending.erase(it);
}

void DeviceMonitor::_removeHandler(const std::string& device) {
    {
        std::lock_guard<std::mutex> lock(_pending_lock);
        _pending.erase(device);
    }

    /* Wait for an add of this node in progress, so it can't add the device
     * after it's removed. */
    auto node_lock = _nodeLock(device);
    std::lock_guard<std::mutex> node_guard(*node_lock);

    try {
        removeDevice(device);
    } catch (std::exception& e) {
        logPrintf(WARN, "Error removing device %s: %s",
                  device.c_str(), e.what());
    }
}

std::shared_ptr<IOMonitor> DeviceMonitor::ioMonitor() const {
    return _io_monitor;
}
