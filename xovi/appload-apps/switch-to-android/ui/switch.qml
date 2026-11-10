// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
import QtQuick 2.5

// Shown the instant the launcher entry is tapped, while the backend script
// publishes the session request through /run/rm-session. The artwork is the
// same file displayd paints for the handoff frame, so from the user's side the
// image appears immediately and simply persists until Android is in front.
Rectangle {
    anchors.fill: parent
    color: "white"

    signal close
    function unloading() {
    }

    Image {
        anchors.fill: parent
        source: "file:///usr/share/remarkable-android/session-switching.jpg"
        fillMode: Image.PreserveAspectCrop
    }
}
