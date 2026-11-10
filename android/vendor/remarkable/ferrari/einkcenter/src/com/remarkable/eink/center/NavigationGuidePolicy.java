// SPDX-License-Identifier: GPL-3.0-or-later
package com.remarkable.eink.center;

import java.util.ArrayList;
import java.util.List;

/** Pure, version-independent policy. Neither screen wake nor an APK update
 * creates a session. These keys must never be migrated/reset on app upgrades. */
final class NavigationGuidePolicy {
    static final String HIDDEN = "remarkable_navigation_guide_hidden";
    static final String LAST_SESSION = "remarkable_navigation_guide_session";

    enum Button { REFRESH, PEN_REFRESH, FAST_INK, MODE, MARGIN_NOTES }

    /** Read the effective SystemUI configuration, including its narrow-screen
     * resource overlay, instead of advertising controls a tablet does not have. */
    static List<Button> buttons(String layout) {
        List<Button> buttons = new ArrayList<>();
        if (layout == null || layout.length() > 2048) return buttons;
        for (String item : layout.split("[;,]")) {
            String key = item.split("\\[", 2)[0].trim();
            Button button;
            switch (key) {
                case "eink_refresh": button = Button.REFRESH; break;
                case "eink_pen_refresh": button = Button.PEN_REFRESH; break;
                case "eink_fast_ink": button = Button.FAST_INK; break;
                case "eink_mode": button = Button.MODE; break;
                case "margin_notes": button = Button.MARGIN_NOTES; break;
                default: continue;
            }
            if (!buttons.contains(button)) buttons.add(button);
        }
        return buttons;
    }

    static String session(String notice) {
        if (notice == null || !notice.matches(
                "android [0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}\\n?"))
            return "";
        return notice.substring(8, 44);
    }

    static boolean shouldShow(boolean hidden, String lastSession, String session,
                              boolean interactive, boolean locked) {
        return !hidden && !session.isEmpty() && !session.equals(lastSession)
                && interactive && !locked;
    }

    interface Store {
        boolean hidePermanently();
    }

    // A failed settings write cannot truthfully honor "don't show again".
    static boolean mayClose(boolean checked, Store store) {
        return !checked || store.hidePermanently();
    }
}
