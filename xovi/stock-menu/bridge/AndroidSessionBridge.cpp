// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#include "AndroidSessionBridge.hpp"

#include <QDebug>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QProcessEnvironment>
#include <QQuickItem>
#include <QQuickPaintedItem>
#include <QQuickWindow>
#include <QTimer>
#include <QTouchEvent>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {
constexpr auto switch_helper =
    "/usr/lib/remarkable-android/appload/switch-to-android/backend/entry";
constexpr auto ready_marker = "/run/rm-session/menu-bridge-ready";
constexpr auto transition_image =
    "/usr/share/remarkable-android/session-switching.jpg";

class TransitionOverlay final : public QQuickPaintedItem {
public:
    explicit TransitionOverlay(QQuickItem* parent)
        : QQuickPaintedItem(parent), image_(QString::fromLatin1(transition_image)) {
        setAntialiasing(false);
        setOpaquePainting(true);
        setAcceptedMouseButtons(Qt::AllButtons);
        setAcceptTouchEvents(true);
    }

    [[nodiscard]] bool valid() const noexcept { return !image_.isNull(); }

    void paint(QPainter* painter) override {
        const QRectF bounds = boundingRect();
        painter->fillRect(bounds, Qt::white);
        if (image_.isNull() || bounds.isEmpty()) return;
        QSizeF fitted = image_.size();
        fitted.scale(bounds.size(), Qt::KeepAspectRatioByExpanding);
        const QRectF target((bounds.width() - fitted.width()) / 2.0,
                            (bounds.height() - fitted.height()) / 2.0,
                            fitted.width(), fitted.height());
        painter->setRenderHint(QPainter::SmoothPixmapTransform, false);
        painter->drawImage(target, image_);
    }

protected:
    void mousePressEvent(QMouseEvent* event) override { event->accept(); }
    void touchEvent(QTouchEvent* event) override { event->accept(); }

private:
    QImage image_;
};
}

AndroidSessionBridge::AndroidSessionBridge(QObject* parent) : QObject(parent) {
    // The QML-facing type deliberately cannot execute a caller-supplied
    // command. It can only invoke the already-audited, state-gated request
    // publisher used by the AppLoad shortcut.
    process_.setProgram(QString::fromLatin1(switch_helper));
    process_.setProcessChannelMode(QProcess::ForwardedChannels);
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.remove(QStringLiteral("LD_PRELOAD"));
    environment.remove(QStringLiteral("XOVI_ROOT"));
    process_.setProcessEnvironment(environment);
    connect(&process_, &QProcess::stateChanged, this,
            [this](QProcess::ProcessState) { emit busyChanged(); });
    connect(&process_, &QProcess::errorOccurred, this,
            [this](QProcess::ProcessError error) {
                qWarning() << "reMarkable Android menu bridge failed:" << error;
                requestPending_ = false;
                requestStarted_ = false;
                hideTransition();
                emit busyChanged();
            });
    connect(&process_,
            QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int exitCode, QProcess::ExitStatus exitStatus) {
                const bool published =
                    exitStatus == QProcess::NormalExit && exitCode == 0;
                requestPending_ = false;
                requestStarted_ = false;
                if (!published) hideTransition();
                emit busyChanged();
            });
    publishReadyMarker();
}

bool AndroidSessionBridge::busy() const noexcept {
    return requestPending_ || process_.state() != QProcess::NotRunning;
}

bool AndroidSessionBridge::requestAndroid() {
    if (busy()) return false;
    if (!showTransition()) return false;

    requestPending_ = true;
    requestStarted_ = false;
    emit busyChanged();
    frameConnection_ = connect(transitionWindow_, &QQuickWindow::frameSwapped,
                               this, [this] { beginRequest(); });
    transition_->setVisible(true);
    transition_->forceActiveFocus();
    transition_->update();
    transitionWindow_->update();
    qInfo() << "reMarkable Android switching overlay queued";

    // The normal path waits for proof that Xochitl submitted the overlay
    // before asking sessiond to stop it. Keep a bounded fallback for a scene
    // graph that suppresses frameSwapped while already tearing down.
    QTimer::singleShot(1500, this, [this] { beginRequest(); });
    return true;
}

bool AndroidSessionBridge::showTransition() {
    QQuickItem* anchor = nullptr;
    for (QObject* candidate = parent(); candidate != nullptr;
         candidate = candidate->parent()) {
        anchor = qobject_cast<QQuickItem*>(candidate);
        if (anchor != nullptr) break;
    }
    if (anchor == nullptr || anchor->window() == nullptr ||
        anchor->window()->contentItem() == nullptr)
        return false;

    transitionWindow_ = anchor->window();
    QQuickItem* content = transitionWindow_->contentItem();
    auto* overlay = new TransitionOverlay(content);
    if (!overlay->valid()) {
        delete overlay;
        transitionWindow_.clear();
        qWarning() << "reMarkable Android switching artwork is unavailable";
        return false;
    }
    overlay->setParentItem(content);
    overlay->setWidth(content->width());
    overlay->setHeight(content->height());
    overlay->setZ(1.0e9);
    overlay->setVisible(false);
    connect(content, &QQuickItem::widthChanged, overlay,
            [overlay, content] { overlay->setWidth(content->width()); });
    connect(content, &QQuickItem::heightChanged, overlay,
            [overlay, content] { overlay->setHeight(content->height()); });
    transition_ = overlay;
    return true;
}

void AndroidSessionBridge::beginRequest() {
    if (!requestPending_ || requestStarted_) return;
    requestStarted_ = true;
    if (frameConnection_) disconnect(frameConnection_);
    frameConnection_ = {};
    qInfo() << "reMarkable Android switching frame submitted; publishing request";
    process_.start(QIODevice::ReadOnly);
}

void AndroidSessionBridge::hideTransition() {
    if (frameConnection_) disconnect(frameConnection_);
    frameConnection_ = {};
    if (transition_) transition_->deleteLater();
    transition_.clear();
    transitionWindow_.clear();
}

void AndroidSessionBridge::publishReadyMarker() const {
    // Sessiond removes this before every Xochitl start and accepts it only
    // when the recorded PID is Xochitl's current MainPID. Because this object
    // is constructed by the injected menu item, the marker proves the QML
    // patch and bridge loaded, rather than merely proving LD_PRELOAD worked.
    // Sessiond removes the marker before it launches Xochitl. Claim the path
    // once rather than allowing a later XOVI-inheriting Qt child to replace
    // Xochitl's PID. A stale or foreign marker therefore fails verification
    // closed instead of being silently repaired by the process under test.
    const int descriptor = ::open(ready_marker,
                                  O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC |
                                      O_NOFOLLOW,
                                  0600);
    if (descriptor < 0) {
        if (errno == EEXIST) return;
        qWarning() << "reMarkable Android menu bridge marker failed:"
                   << std::strerror(errno);
        return;
    }
    char buffer[48]{};
    const int length = std::snprintf(buffer, sizeof(buffer), "%ld\n",
                                     static_cast<long>(::getpid()));
    if (length <= 0 ||
        ::write(descriptor, buffer, static_cast<size_t>(length)) !=
            static_cast<ssize_t>(length)) {
        qWarning() << "reMarkable Android menu bridge marker write failed";
    }
    ::close(descriptor);
}
