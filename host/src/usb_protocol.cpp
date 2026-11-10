// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "rm_android/usb_protocol.hpp"

namespace rm::android::usb {

AndroidUsbState android_usb_state(bool vbus_online, std::string_view udc_state) {
    if (!vbus_online) return AndroidUsbState::disconnected;
    // A suspended host is still physically attached, but cannot complete a
    // transfer until it wakes.  Every other pre-configured UDC state likewise
    // means cable-present rather than data-ready.
    return udc_state == "configured" ? AndroidUsbState::configured
                                      : AndroidUsbState::connected;
}

std::string_view android_usb_state_name(AndroidUsbState state) {
    switch (state) {
        case AndroidUsbState::disconnected: return "DISCONNECTED";
        case AndroidUsbState::connected: return "CONNECTED";
        case AndroidUsbState::configured: return "CONFIGURED";
    }
    return "DISCONNECTED";
}

Decision assess_set_mtp(const GadgetView& view, bool want_mtp,
                        bool privileged_disarm) {
    if (!view.gadget_present) return {Action::none, BlockReason::gadget_missing};
    if (!view.session_android && !(privileged_disarm && !want_mtp))
        return {Action::none, BlockReason::wrong_session};
    if (!view.mtp_links_valid())
        return {Action::none, BlockReason::configuration_mismatch};
    if (want_mtp) {
        if (view.mtp_fully_linked()) {
            if (!view.mtp_lifeline_intact())
                return {Action::none, BlockReason::lifeline_missing};
            return {Action::none, BlockReason::none};
        }
        // A missing c.1 MTP link under the single-config profile is repairable.
        // Otherwise arming starts from the complete stock two-config topology.
        if (!view.mtp_lifeline_intact() && !view.stock_lifeline_intact())
            return {Action::none, BlockReason::lifeline_missing};
        if (!view.udc_bound) return {Action::none, BlockReason::udc_unbound};
        if (!view.ffs_ready) return {Action::none, BlockReason::ffs_not_ready};
        return {Action::link, BlockReason::none};
    }
    if (!view.mtp_any_present() && view.stock_lifeline_intact())
        return {Action::none, BlockReason::none};
    // Disarming must also heal an interrupted single-config profile whose MTP
    // link is absent; retaining RNDIS is sufficient to make that safe.
    if (!view.mtp_lifeline_intact() && !view.stock_lifeline_intact())
        return {Action::none, BlockReason::lifeline_missing};
    if (!view.udc_bound) return {Action::none, BlockReason::udc_unbound};
    return {Action::unlink, BlockReason::none};
}

std::string_view block_reason_name(BlockReason reason) {
    switch (reason) {
        case BlockReason::none: return "none";
        case BlockReason::gadget_missing: return "gadget-missing";
        case BlockReason::wrong_session: return "wrong-session";
        case BlockReason::lifeline_missing: return "lifeline-missing";
        case BlockReason::ffs_not_ready: return "ffs-not-ready";
        case BlockReason::udc_unbound: return "udc-unbound";
        case BlockReason::configuration_mismatch: return "configuration-mismatch";
    }
    return "unknown";
}

}  // namespace rm::android::usb
