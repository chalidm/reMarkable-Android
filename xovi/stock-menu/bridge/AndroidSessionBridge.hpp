// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#pragma once

#include <QObject>
#include <QMetaObject>
#include <QPointer>
#include <QProcess>

class QQuickItem;
class QQuickWindow;

class AndroidSessionBridge : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)

public:
    explicit AndroidSessionBridge(QObject* parent = nullptr);

    [[nodiscard]] bool busy() const noexcept;
    Q_INVOKABLE bool requestAndroid();

signals:
    void busyChanged();

private:
    bool showTransition();
    void beginRequest();
    void hideTransition();
    void publishReadyMarker() const;

    bool requestPending_{};
    bool requestStarted_{};
    QPointer<QQuickItem> transition_;
    QPointer<QQuickWindow> transitionWindow_;
    QMetaObject::Connection frameConnection_;
    QProcess process_;
};
