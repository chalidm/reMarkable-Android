// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <string_view>

namespace rm::android::usb {

// The broker's view of the gadget before a function change. Collected fresh
// for every request; nothing here is cached across requests.
struct GadgetView {
    bool gadget_present{};
    bool session_android{};
    // The SSH lifeline has two deliberate shapes. Stock exposes RNDIS in c.1
    // and ECM in c.2. Windows only loads usbccgp automatically for a single-
    // configuration composite, so the Android MTP profile temporarily removes
    // c.2 while retaining RNDIS in c.1.
    bool rndis_linked{};
    bool stock_config_present{};
    bool ecm_linked{};
    // MTP belongs only to c.1. Keep the c.2 observations so stale/foreign
    // topology is detected instead of silently removed.
    bool mtp_c1_linked{};
    bool mtp_c2_linked{};
    bool mtp_c1_present{};
    bool mtp_c2_present{};
    // ep1..ep3 exist, i.e. the guest has written its MTP descriptors.
    bool ffs_ready{};
    bool udc_bound{};

    [[nodiscard]] constexpr bool mtp_fully_linked() const noexcept {
        return mtp_c1_linked && !mtp_c2_present && !stock_config_present;
    }

    [[nodiscard]] constexpr bool mtp_any_linked() const noexcept {
        return mtp_c1_linked || mtp_c2_linked;
    }

    [[nodiscard]] constexpr bool mtp_any_present() const noexcept {
        return mtp_c1_present || mtp_c2_present;
    }

    [[nodiscard]] constexpr bool mtp_links_valid() const noexcept {
        return mtp_c1_present == mtp_c1_linked &&
               mtp_c2_present == mtp_c2_linked;
    }

    [[nodiscard]] constexpr bool stock_lifeline_intact() const noexcept {
        return rndis_linked && stock_config_present && ecm_linked;
    }

    [[nodiscard]] constexpr bool mtp_lifeline_intact() const noexcept {
        return rndis_linked && !stock_config_present;
    }
};

enum class Action {
    none,
    link,
    unlink,
};

enum class BlockReason {
    none,
    gadget_missing,
    wrong_session,
    lifeline_missing,
    ffs_not_ready,
    udc_unbound,
    configuration_mismatch,
};

// Legacy android_usb exposed three states to UsbDeviceManager.  The Paper Pro
// has no legacy gadget node, so the host broker derives the same contract from
// physical VBUS and the ChipIdea UDC enumeration ladder.
enum class AndroidUsbState {
    disconnected,
    connected,
    configured,
};

AndroidUsbState android_usb_state(bool vbus_online, std::string_view udc_state);
std::string_view android_usb_state_name(AndroidUsbState state);

struct Decision {
    Action action{Action::none};
    BlockReason reason{BlockReason::none};
};

// Pure policy for usb.setFunctions. Idempotent requests decide Action::none
// with no error so the HAL's boot-time replay of a persisted mode never
// causes a spurious re-enumeration.
// Root-owned host coordination may disarm MTP after the session state has
// already moved to to-stock/stock. Enabling MTP remains Android-only.
Decision assess_set_mtp(const GadgetView& view, bool want_mtp,
                        bool privileged_disarm = false);

std::string_view block_reason_name(BlockReason reason);

}  // namespace rm::android::usb
