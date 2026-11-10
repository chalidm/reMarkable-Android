// SPDX-License-Identifier: GPL-3.0-or-later
package com.remarkable.eink.center;

import java.util.Arrays;
import java.io.File;
import javax.xml.parsers.DocumentBuilderFactory;
import org.w3c.dom.Element;
import static com.remarkable.eink.center.NavigationGuidePolicy.Button.*;

public final class NavigationGuidePolicyTest {
    private static void check(boolean condition) {
        if (!condition) throw new AssertionError();
    }
    public static void main(String[] args) throws Exception {
        // Exercise the actual shipped Move / Paper Pro navigation overlays,
        // including their Quickstep variants, not just hand-copied examples.
        for (int i = 0; i < args.length; ++i) {
            var document = DocumentBuilderFactory.newInstance().newDocumentBuilder()
                    .parse(new File(args[i]));
            var entries = document.getElementsByTagName("string");
            int checked = 0;
            for (int j = 0; j < entries.getLength(); ++j) {
                var entry = (Element) entries.item(j);
                if (!entry.getAttribute("name").startsWith("config_navBarLayout")) continue;
                check(NavigationGuidePolicy.buttons(entry.getTextContent()).equals(i == 0
                        ? Arrays.asList(REFRESH, MODE, FAST_INK)
                        : Arrays.asList(REFRESH, PEN_REFRESH, FAST_INK, MODE, MARGIN_NOTES)));
                ++checked;
            }
            check(checked == 2);
        }
        check(NavigationGuidePolicy.buttons("eink_refresh[1WC],eink_mode[1WC],"
                + "eink_fast_ink[1WC];;back[1WC],home[1WC],recent[1WC]")
                .equals(Arrays.asList(REFRESH, MODE, FAST_INK)));
        check(NavigationGuidePolicy.buttons("eink_refresh[1WC],eink_pen_refresh[1WC],"
                + "eink_fast_ink[1WC],eink_mode[1WC],margin_notes[1WC];;back,home,recent")
                .equals(Arrays.asList(REFRESH, PEN_REFRESH, FAST_INK, MODE, MARGIN_NOTES)));
        check(NavigationGuidePolicy.buttons("back,home,recent").isEmpty());
        check(NavigationGuidePolicy.buttons(null).isEmpty());
        check(NavigationGuidePolicy.buttons("eink_refresh,eink_refresh,unknown")
                .equals(Arrays.asList(REFRESH)));
        String a = "aaaaaaaa-1234-4567-8901-123456789abc";
        String b = "bbbbbbbb-1234-4567-8901-123456789abc";
        check(NavigationGuidePolicy.session("android " + a + "\n").equals(a));
        check(NavigationGuidePolicy.session("android " + b).equals(b));
        for (String invalid : new String[] {null, "inactive", "", "android /bad",
                "android " + a + "\nextra", "android " + a + "\r\n", "android " + a + " "})
            check(NavigationGuidePolicy.session(invalid).isEmpty());
        check(NavigationGuidePolicy.shouldShow(false, null, a, true, false)); // first boot
        check(!NavigationGuidePolicy.shouldShow(false, a, a, true, false)); // wake / restart
        check(NavigationGuidePolicy.shouldShow(false, a, b, true, false)); // stock return
        check(!NavigationGuidePolicy.shouldShow(true, a, b, true, false)); // permanent
        check(!NavigationGuidePolicy.shouldShow(true, null, a, true, false)); // lost app cache
        check(!NavigationGuidePolicy.shouldShow(false, null, "", true, false)); // not ready
        check(!NavigationGuidePolicy.shouldShow(false, null, a, false, false)); // asleep
        check(!NavigationGuidePolicy.shouldShow(false, null, a, true, true)); // lock screen
        int[] writes = {0};
        NavigationGuidePolicy.Store store = () -> { ++writes[0]; return true; };
        check(NavigationGuidePolicy.mayClose(false, store));
        check(writes[0] == 0);
        check(NavigationGuidePolicy.mayClose(true, store));
        check(writes[0] == 1);
        check(!NavigationGuidePolicy.mayClose(true, () -> false));
        check(NavigationGuidePolicy.HIDDEN.equals("remarkable_navigation_guide_hidden"));
        System.out.println("navigation guide policy tests passed");
    }
}
