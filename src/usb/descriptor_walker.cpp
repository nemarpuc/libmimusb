// SPDX-License-Identifier: MIT
// Copyright (c) 2026 libmimusb contributors
/*
 * Descriptor layouts: USB 2.0 9.6.1 (Device), 9.6.3 (Configuration), 9.6.5 (Interface), 9.6.6
 * (Endpoint); the Interface Association Descriptor ECN; USB 3.2 9.6.2 (Binary Object Store).
 */

#include "usb/descriptor_walker.hpp"

#include <algorithm>
#include <vector>

namespace mimusb::usb {

namespace {

constexpr std::uint8_t kTypeInterface = 4;
constexpr std::uint8_t kTypeEndpoint = 5;
constexpr std::uint8_t kTypeAssociation = 0x0B;
constexpr std::uint8_t kTypeBos = 0x0F;
constexpr std::uint8_t kTypeDeviceCapability = 0x10;

mimusb_result refuse(ComposerError* error, mimusb_result result, const char* field,
                     const char* reason, std::uint32_t offset, std::uint32_t length) {
    if (error != nullptr)
        *error = ComposerError{result, field, reason, offset, length, 0};
    return result;
}

std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8U));
}

} // namespace

mimusb_result check_bos(const std::uint8_t* bos, const std::size_t length,
                        const ComposerLimits& lim, const char* field, ComposerError* error) {
    const auto size = static_cast<std::uint32_t>(length);
    if (bos == nullptr || length < 5U)
        return refuse(error, MIMUSB_ERR_PARAM, field,
                      "A BOS descriptor has a 5-byte header (USB 3.2 9.6.2).", 0, size);
    if (length > lim.max_bos_bytes)
        return refuse(error, MIMUSB_ERR_OVERFLOW, field,
                      "The BOS descriptor is longer than the board holds "
                      "(mimusb_board_limits.max_bos_bytes).",
                      static_cast<std::uint32_t>(lim.max_bos_bytes), size);
    if (bos[0] != 5U)
        return refuse(error, MIMUSB_ERR_PARAM, field,
                      "bLength of a BOS descriptor is 5 (USB 3.2 9.6.2).", 0, bos[0]);
    if (bos[1] != kTypeBos)
        return refuse(error, MIMUSB_ERR_PARAM, field,
                      "bDescriptorType of a BOS descriptor is 0x0F (USB 3.2 9.6.2).", 1, bos[1]);
    if (le16(&bos[2]) != length)
        return refuse(error, MIMUSB_ERR_PARAM, field,
                      "wTotalLength of a BOS descriptor is the length of all of it.", 2,
                      le16(&bos[2]));
    std::size_t at = 5U;
    std::uint32_t found = 0U;
    while (at < length) {
        const std::uint8_t l = bos[at];
        if (l < 3U || at + l > length)
            return refuse(error, MIMUSB_ERR_PARAM, field,
                          "A device capability descriptor is at least 3 bytes (bLength, "
                          "bDescriptorType, bDevCapabilityType) and stays inside the BOS "
                          "descriptor (USB 3.2 9.6.2).",
                          static_cast<std::uint32_t>(at), l);
        if (bos[at + 1] != kTypeDeviceCapability)
            return refuse(error, MIMUSB_ERR_PARAM, field,
                          "bDescriptorType of a device capability descriptor is 0x10 (USB 3.2 "
                          "9.6.2).",
                          static_cast<std::uint32_t>(at + 1U), bos[at + 1]);
        at += l;
        ++found;
    }
    if (found != bos[4])
        return refuse(error, MIMUSB_ERR_PARAM, field,
                      "bNumDeviceCaps is not the number of capability descriptors the BOS "
                      "descriptor holds; the number found is in length.",
                      4, found);
    return MIMUSB_OK;
}

mimusb_result walk_descriptors(const std::uint8_t* device, const std::size_t device_length,
                               const std::uint8_t* configuration,
                               const std::size_t configuration_length, const std::uint8_t* bos,
                               const std::size_t bos_length, const ComposerLimits& lim,
                               WalkedDescriptors* out, ComposerError* error) {
    *out = WalkedDescriptors{};
    constexpr const char* kDevice = "descriptors.device";
    constexpr const char* kConfig = "descriptors.configuration";

    // Raw descriptor bytes: check only what the board and library need for memory bounds and
    // endpoint discovery; leave USB 2.0 / USB 3.2 spec validation to the target OS.
    if (device == nullptr || device_length != 18U)
        return refuse(error, MIMUSB_ERR_PARAM, kDevice, "The device descriptor is 18 bytes.", 0,
                      static_cast<std::uint32_t>(device_length));
    out->bcd_usb = le16(&device[2]);

    if (configuration == nullptr || configuration_length < 9U)
        return refuse(error, MIMUSB_ERR_PARAM, kConfig,
                      "The configuration descriptor has at least a 9-byte header.", 0,
                      static_cast<std::uint32_t>(configuration_length));
    if (configuration_length > lim.max_config_bytes)
        return refuse(error, MIMUSB_ERR_OVERFLOW, kConfig,
                      "The configuration descriptor is longer than the board holds "
                      "(mimusb_board_limits.max_config_descriptor_bytes).",
                      static_cast<std::uint32_t>(lim.max_config_bytes),
                      static_cast<std::uint32_t>(configuration_length));
    const std::uint8_t* c = configuration;
    const auto total = static_cast<std::uint32_t>(configuration_length);
    if (c[0] < 9U || c[0] > configuration_length || le16(&c[2]) > configuration_length)
        return refuse(error, MIMUSB_ERR_PARAM, kConfig,
                      "The configuration header bLength must be 9 to configuration_length and "
                      "wTotalLength must fit within configuration_length.",
                      (c[0] < 9U || c[0] > configuration_length) ? 0U : 2U,
                      (c[0] < 9U || c[0] > configuration_length) ? c[0] : le16(&c[2]));

    std::vector<std::uint8_t> settings(lim.max_interfaces, 0U);
    std::uint8_t interface_number = 0, alternate = 0;
    std::uint32_t pos = c[0];
    bool inside = false;
    while (pos < total) {
        const std::uint8_t l = c[pos];
        if (l < 2U || pos + l > total)
            return refuse(error, MIMUSB_ERR_PARAM, kConfig,
                          "Every descriptor's bLength is at least 2 and stays inside the "
                          "configuration descriptor.",
                          pos, l);
        const std::uint8_t type = c[pos + 1U];
        if (type == kTypeInterface || type == kTypeAssociation)
            inside = false;
        switch (type) {
        case kTypeAssociation:
            break;
        case kTypeInterface: {
            if (l < 9U)
                return refuse(error, MIMUSB_ERR_PARAM, kConfig,
                              "An interface descriptor is at least 9 bytes.", pos, l);
            const std::uint8_t number = c[pos + 2U];
            const std::uint8_t alt = c[pos + 3U];
            if (number >= lim.max_interfaces)
                return refuse(error, MIMUSB_ERR_OVERFLOW, kConfig,
                              "The interface number exceeds the board's maximum interfaces "
                              "(mimusb_board_limits.max_interfaces_any).",
                              static_cast<std::uint32_t>(lim.max_interfaces),
                              static_cast<std::uint32_t>(number) + 1U);
            if (alt == 0U) {
                if (settings[number] == 0U)
                    ++out->interface_count;
                settings[number] = 1U;
            } else {
                if (settings[number] == 0U || settings[number] == 255U)
                    return refuse(error, MIMUSB_ERR_PARAM, kConfig,
                                  "An alternate setting requires setting 0 of the same interface "
                                  "first (and at most 255 settings).",
                                  pos + 3U, alt);
                ++settings[number];
            }
            inside = true;
            interface_number = number;
            alternate = alt;
            break;
        }
        case kTypeEndpoint: {
            if (!inside || l < 7U)
                return refuse(error, MIMUSB_ERR_PARAM, kConfig,
                              "An endpoint descriptor is at least 7 bytes and follows an "
                              "interface descriptor.",
                              pos, l);
            const std::uint8_t address = c[pos + 2U];
            const std::uint8_t number = address & 0x0FU;
            const std::uint8_t attributes = c[pos + 3U];
            const std::uint8_t xfer = attributes & 0x03U;
            const std::uint16_t max_packet_size = le16(&c[pos + 4U]);
            const std::uint8_t interval = c[pos + 6U];
            if (number == 0U || number > lim.max_endpoint_number)
                return refuse(
                    error, MIMUSB_ERR_OVERFLOW, kConfig,
                    "Endpoint number must be 1 to mimusb_board_limits.max_endpoint_number.",
                    static_cast<std::uint32_t>(lim.max_endpoint_number), number);
            const std::uint16_t pkt_size =
                xfer == MIMUSB_TRANSFER_ISOCHRONOUS ? static_cast<std::uint16_t>(max_packet_size & 0x07FFU)
                                                    : max_packet_size;
            if (xfer == MIMUSB_TRANSFER_ISOCHRONOUS) {
                if ((lim.transfer_types & (1U << MIMUSB_TRANSFER_ISOCHRONOUS)) == 0U)
                    return refuse(error, MIMUSB_ERR_UNSUPPORTED, kConfig,
                                  "This board does not support isochronous endpoints.", pos + 3U,
                                  attributes);
                if (pkt_size == 0U || pkt_size > lim.max_transfer_bytes)
                    return refuse(error, MIMUSB_ERR_OVERFLOW, kConfig,
                                  "Isochronous max_packet_size must be 1 to max_transfer_bytes.",
                                  static_cast<std::uint32_t>(lim.max_transfer_bytes), pkt_size);
            } else {
                if (pkt_size == 0U || pkt_size > lim.max_endpoint_bytes)
                    return refuse(error, MIMUSB_ERR_OVERFLOW, kConfig,
                                  "Endpoint max_packet_size must be 1 to max_endpoint_bytes.",
                                  static_cast<std::uint32_t>(lim.max_endpoint_bytes), pkt_size);
            }
            out->endpoints.push_back(WalkedEndpoint{address, xfer, interval, pkt_size,
                                                    interface_number, alternate, pos});
            break;
        }
        default:
            break;
        }
        pos += l;
    }
    if (out->interface_count == 0U)
        return refuse(error, MIMUSB_ERR_PARAM, kConfig, "The configuration has no interface.", 9,
                      0);

    if (bos != nullptr && bos_length > lim.max_bos_bytes)
        return refuse(error, MIMUSB_ERR_OVERFLOW, "descriptors.bos",
                      "The BOS descriptor is longer than the board holds "
                      "(mimusb_board_limits.max_bos_bytes).",
                      static_cast<std::uint32_t>(lim.max_bos_bytes),
                      static_cast<std::uint32_t>(bos_length));
    return MIMUSB_OK;
}

} // namespace mimusb::usb
