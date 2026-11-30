// SPDX-License-Identifier: LGPL-2.1-or-later
#include <ilxqtpanelplugin.h>
#include <xdgmenu.h>
#include <xdgdesktopfile.h>
#include <QDomElement>
#include <QHash>
#include <QDebug>
#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QCheckBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QFileDialog>
#include <QSpinBox>
#include <QToolButton>
#include <QFontMetrics>
#include <QDrag>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QMenu>
#include <QCursor>
#include <QLibrary>
#include <QDateTime>
#include <QPainter>
#include <QStyleOptionButton>
#include <QImageReader>
#include <functional>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIcon>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QLineEdit>
#include <QMouseEvent>
#include <QProcess>
#include <QWindow>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSet>
#include <QFrame>
#include <QFont>
#include <QStandardPaths>
#include <QVBoxLayout>
#include <QTimer>
#include <QEvent>
#include <QEnterEvent>
#include <QHideEvent>
#include <QSizePolicy>
#include <QStyle>
#include <QWidget>
#include <QPointer>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusError>
#include <QDBusReply>
#include <QClipboard>
#include <QGuiApplication>
#ifdef DASHBOARD_HAS_LAYER_SHELL
#include <LayerShellQt/Window>
// Older LayerShellQt releases do not expose this optional setting.
template<class T>
static auto dashboardKeepOnDismiss(T *window, int)
    -> decltype(window->setCloseOnDismissed(false), void()) {
    window->setCloseOnDismissed(false);
}
template<class T>
static void dashboardKeepOnDismiss(T *, long) {}
#endif
#ifdef DASHBOARD_HAS_KGLOBALACCEL
#include <QAction>
#include <KGlobalAccel>
#endif
#ifdef DASHBOARD_HAS_LXQT_GLOBALKEYS
#include <lxqt-globalkeys.h>
#endif
#include <algorithm>

// Keep the scrollbar's layout width allocated even when no scrolling is
// necessary.  When its range is zero, paint nothing in that reserved gutter.
// The scrollbar remains a real, interactive Qt scrollbar when needed.
class ReservedGutterScrollBar final : public QScrollBar {
public:
    explicit ReservedGutterScrollBar(QWidget *parent = nullptr)
        : QScrollBar(Qt::Vertical, parent) {
        connect(this, &QScrollBar::rangeChanged, this,
                [this](int, int) { update(); });
    }
protected:
    void paintEvent(QPaintEvent *event) override {
        if (maximum() > minimum()) {
            QScrollBar::paintEvent(event);
            return;
        }
        // The gutter is reserved even when the scrollbar is not needed.
        // Draw a subtle separator only while the scrollbar has no range.
        QPainter painter(this);
        painter.setPen(QPen(QColor(108, 115, 126, 140), 1));
        const int x = width() / 2;
        const int inset = height() / 20; // Centre a line at 90% of gutter height.
        painter.drawLine(x, inset, x, height() - 1 - inset);
    }
};

// Favourites only: keep the native Qt scrollbar and its draggable thumb,
// but inset the entire scrollbar widget when scrolling is available.
// The scroll area's own layout continues to reserve the original gutter.
class InsetFavouritesScrollArea final : public QScrollArea {
public:
    explicit InsetFavouritesScrollArea(QWidget *parent = nullptr)
        : QScrollArea(parent) {}

    void enableScrollbarInset() {
        QScrollBar *bar = verticalScrollBar();
        bar->installEventFilter(this);
        connect(bar, &QScrollBar::rangeChanged, this,
                [this](int, int) { scheduleInset(); });
        scheduleInset();
    }

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == verticalScrollBar() &&
            (event->type() == QEvent::Move || event->type() == QEvent::Resize)) {
            scheduleInset();
        }
        return QScrollArea::eventFilter(watched, event);
    }

    void resizeEvent(QResizeEvent *event) override {
        QScrollArea::resizeEvent(event);
        scheduleInset();
    }

private:
    bool insetScheduled_ = false;

    void scheduleInset() {
        if (insetScheduled_) return;
        insetScheduled_ = true;
        QTimer::singleShot(0, this, [this] {
            insetScheduled_ = false;
            QScrollBar *bar = verticalScrollBar();
            if (!bar || !viewport()) return;
            // Use the viewport's current geometry, not the scrollbar's
            // already-inset geometry, to prevent cumulative shortening.
            const QRect view = viewport()->geometry();
            const bool scrollable = bar->maximum() > bar->minimum();
            const int inset = scrollable && view.height() > 80 ? 40 : 0;
            QRect desired = bar->geometry();
            desired.setTop(view.top() + inset);
            desired.setHeight(qMax(0, view.height() - 2 * inset));
            if (bar->geometry() != desired) bar->setGeometry(desired);
        });
    }
};

struct ApplicationEntry {
    QString name, icon, exec, path;
    QStringList categories;
};

// Menu categories and application membership come from QtXdg's resolved XDG
// menu tree, not the raw Categories= field in desktop entries.
struct MenuCatalog {
    QList<ApplicationEntry> applications;
    QList<QPair<QString, QString>> categories; // stable key, displayed label
};

static void collectMenu(const QDomElement &menu, const QString &parentKey,
                        const QString &parentLabel, MenuCatalog &catalog,
                        QHash<QString, int> &indices) {
    const QString menuName = menu.attribute(QStringLiteral("name"));
    const QString menuTitle = menu.attribute(QStringLiteral("title"), menuName);
    const QString key = parentKey.isEmpty() ? menuName : parentKey + QLatin1Char('/') + menuName;
    const QString label = parentLabel.isEmpty() ? menuTitle : parentLabel + QStringLiteral(" / ") + menuTitle;
    const bool root = parentKey.isEmpty();
    for (QDomElement child = menu.firstChildElement(); !child.isNull(); child = child.nextSiblingElement()) {
        if (child.tagName() != QStringLiteral("AppLink")) continue;
        const QString file = child.attribute(QStringLiteral("desktopFile"));
        if (file.isEmpty()) continue;
        XdgDesktopFile desktop;
        if (!desktop.load(file) || desktop.type() != XdgDesktopFile::ApplicationType ||
            !desktop.isShown()) continue;
        const QString name = desktop.name();
        if (name.isEmpty()) continue;
        auto found = indices.constFind(file);
        if (found == indices.cend()) {
            indices.insert(file, catalog.applications.size());
            catalog.applications.append({name, desktop.iconName(),
                desktop.value(QStringLiteral("Exec")).toString(), file,
                root ? QStringList{} : QStringList{key}});
        } else if (!root && !catalog.applications[*found].categories.contains(key)) {
            catalog.applications[*found].categories.append(key);
        }
    }
    // The first (root) menu represents All Applications, not a category.
    if (!root) catalog.categories.append({key, label});
    for (QDomElement child = menu.firstChildElement(); !child.isNull(); child = child.nextSiblingElement()) {
        if (child.tagName() == QStringLiteral("Menu"))
            collectMenu(child, key, root ? QString() : label, catalog, indices);
    }
}

static MenuCatalog discoverApplications() {
    MenuCatalog catalog;
    const QStringList candidates{QStringLiteral("panel-applications.menu"),
                                 QStringLiteral("applications.menu")};
    bool loaded = false;
    for (const QString &candidate : candidates) {
        XdgMenu menu;
        menu.setEnvironments(QStringLiteral("LXQt"));
        const QString menuFile = XdgMenu::getMenuFileName(candidate);
        if (menuFile.isEmpty() || !menu.read(menuFile))
            continue;
        QHash<QString, int> indices;
        collectMenu(menu.xml().documentElement(), QString(), QString(), catalog, indices);
        loaded = true;
        break;
    }
    if (!loaded) {
        qWarning() << "Dashboard: unable to read LXQt application menu" << candidates;
        return catalog;
    }
    std::sort(catalog.applications.begin(), catalog.applications.end(),
              [](const auto &a, const auto &b) { return a.name.localeAwareCompare(b.name) < 0; });
    return catalog;
}

static bool launchApplication(const ApplicationEntry &app) {
    XdgDesktopFile desktop;
    return desktop.load(app.path) && desktop.startDetached();
}

// Buttons carry the desktop-file identity; drag operations never execute applications.
static bool favouriteDragActive = false;
class AppButton final : public QPushButton {
public:
    explicit AppButton(const QString &label, const QString &desktopPath, QWidget *parent = nullptr)
        : QPushButton(label, parent), desktopPath_(desktopPath) {
        // Only favourite tiles accept drops; centre application tiles are drag sources only.
        setAcceptDrops(false);
    }
    std::function<void(const QString &, const QString &)> dropped;
    std::function<void()> dragFinished;
    void setDragIcon(const QPixmap &pixmap) { dragIcon_ = pixmap; }
protected:
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() == Qt::LeftButton) dragStart_ = e->pos();
        QPushButton::mousePressEvent(e);
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (!(e->buttons() & Qt::LeftButton) ||
            (e->pos() - dragStart_).manhattanLength() < QApplication::startDragDistance()) {
            QPushButton::mouseMoveEvent(e);
            return;
        }
        auto *mime = new QMimeData;
        mime->setData("application/x-lxqt-dashboard-favourite", desktopPath_.toUtf8());
        auto *drag = new QDrag(this);
        drag->setMimeData(mime);
        if (!dragIcon_.isNull()) {
            drag->setPixmap(dragIcon_);
            drag->setHotSpot(QPoint(dragIcon_.width() / 2, dragIcon_.height() / 2));
        }
        favouriteDragActive = true;
        drag->exec(Qt::MoveAction);
        favouriteDragActive = false;
        if (dragFinished) dragFinished();
    }
    void dragEnterEvent(QDragEnterEvent *e) override {
        if (e->mimeData()->hasFormat("application/x-lxqt-dashboard-favourite")) e->acceptProposedAction();
    }
    void dropEvent(QDropEvent *e) override {
        const QString source = QString::fromUtf8(e->mimeData()->data("application/x-lxqt-dashboard-favourite"));
        if (dropped && !source.isEmpty()) { dropped(source, desktopPath_); e->acceptProposedAction(); }
    }
private:
    QString desktopPath_;
    QPoint dragStart_;
    QPixmap dragIcon_;
};

class FavouriteDropArea final : public QFrame {
public:
    explicit FavouriteDropArea(QWidget *parent = nullptr) : QFrame(parent) { setAcceptDrops(true); }
    std::function<void(const QString &)> dropped;
protected:
    void dragEnterEvent(QDragEnterEvent *e) override {
        if (e->mimeData()->hasFormat("application/x-lxqt-dashboard-favourite")) e->acceptProposedAction();
    }
    void dropEvent(QDropEvent *e) override {
        const QString source = QString::fromUtf8(e->mimeData()->data("application/x-lxqt-dashboard-favourite"));
        if (dropped && !source.isEmpty()) { dropped(source); e->acceptProposedAction(); }
    }
};

// Keep the original 12px heading gap. Draw the same 90%-width rule,
// changing only the two endpoints facing the Favourites/Applications gap.
// The Applications/Categories-facing endpoints remain completely unchanged.
class HeadingDivider final : public QWidget {
public:
    enum class Section { Favourites, Applications, Categories };
    explicit HeadingDivider(Section section, QWidget *parent = nullptr)
        : QWidget(parent), section_(section) { setFixedHeight(12); }
    void alignLeftGapTo(HeadingDivider *favouritesDivider, QScrollBar *favouritesScrollbar) {
        favouritesDivider_ = favouritesDivider;
        favouritesScrollbar_ = favouritesScrollbar;
        update();
    }
protected:
    void paintEvent(QPaintEvent *) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, false);
        painter.setPen(QPen(QColor(108, 115, 126, 140), 1));
        int left = section_ == Section::Applications ? 15 : width() / 20;
        int right = width() - 1 - width() / 20;
        // The scrollbar centre sits half a scrollbar-width inside the
        // Favourites/Applications boundary. Shift the facing endpoints
        // left equally, leaving the opposite ends untouched.
        const int gutterWidth = style()->pixelMetric(QStyle::PM_ScrollBarExtent);
        const int correction = gutterWidth / 2 + 9; // 9 = half the 18px column gap
        if (section_ == Section::Favourites) right -= correction + 10;
        // Applications uses its own 5%-inset starting point; do not override it
        // with coordinates mapped from the Favourites scrollbar.
        painter.drawLine(qMax(0, left), height() / 2,
                         qMax(qMax(0, left), right), height() / 2);
    }
private:
    Section section_;
    HeadingDivider *favouritesDivider_ = nullptr;
    QScrollBar *favouritesScrollbar_ = nullptr;
};

static HeadingDivider *addHeadingDivider(QVBoxLayout *column, HeadingDivider::Section section) {
    auto *divider = new HeadingDivider(section);
    column->addWidget(divider);
    return divider;
}

class DashboardWindow final : public QWidget {
public:
    std::function<void(bool)> onDashboardHidden;
#ifdef DASHBOARD_HAS_LAYER_SHELL
    bool layerShellConfigured_ = false;
#endif
    void reloadSectionHeadings() {
        QSettings config(QStringLiteral("LXQt"), QStringLiteral("DashboardWidget"));
        if (favouritesTitle_) favouritesTitle_->setText(
            config.value(QStringLiteral("headings/favourites"), QStringLiteral("Favourites")).toString());
        if (categoriesTitle_) categoriesTitle_->setText(
            config.value(QStringLiteral("headings/categories"), QStringLiteral("Categories")).toString());
    }
    DashboardWindow() : QWidget(nullptr, Qt::Window) {
        qApp->installEventFilter(this);
        reloadMenu();
        setWindowTitle(QStringLiteral("LXQt Dashboard"));
        setObjectName(QStringLiteral("dashboardWindow"));
        setStyleSheet(QStringLiteral(
            "#dashboardWindow { background: #20242c; }"
            "QLabel { color: white; }"
            "QLineEdit { padding: 10px; font-size: 17px; }"
            ));
        auto *outer = new QVBoxLayout(this);
        outer->setContentsMargins(35, 25, 35, 25);
        // The heading and search field share the centre column's exact
        // horizontal layout allocation (3:6:2), including column spacing.
        auto *top = new QHBoxLayout;
        top->setSpacing(18);
        auto *topLeft = new QWidget;
        auto *topLeftLayout = new QVBoxLayout(topLeft);
        topLeftLayout->setContentsMargins(0, 0, 0, 0);
        auto *topCentre = new QWidget;
        auto *topCentreLayout = new QVBoxLayout(topCentre);
        topCentreLayout->setContentsMargins(0, 0, 0, 0);
        auto *title = new QLabel(QStringLiteral("Applications"));
        QFont titleFont = title->font(); titleFont.setPointSize(25); titleFont.setBold(true);
        title->setFont(titleFont);
        title->setAlignment(Qt::AlignHCenter);
        topCentreLayout->addWidget(title);
        search_ = new QLineEdit;
        search_->setPlaceholderText(QStringLiteral("Search applications…"));
        topCentreLayout->addWidget(search_);
        auto *topRight = new QWidget;
        top->addWidget(topLeft, 3);
        top->addWidget(topCentre, 6);
        top->addWidget(topRight, 2);
        outer->addLayout(top);
        outer->addSpacing(24); // Breathing room between search and the three content columns.
        auto *columns = new QHBoxLayout;
        columns->setSpacing(18);
        outer->addLayout(columns, 1);

        // Left: three-column favourites grid, also accepts application drops.
        auto *favColumn = new QVBoxLayout;
        favColumn->setSpacing(0);
        auto *favTitle = new QLabel(QStringLiteral("Favourites"));
        favouritesTitle_ = favTitle;
        QFont sectionFont = favTitle->font();
        sectionFont.setPointSize(15);
        favTitle->setFont(sectionFont);
        favColumn->addWidget(favTitle);
        auto *favouritesDivider = addHeadingDivider(favColumn, HeadingDivider::Section::Favourites); // 12px gap with a centred 1px rule.
        favouriteHost_ = new FavouriteDropArea;
        favouriteHost_->setObjectName(QStringLiteral("favouritesArea"));
        favouriteHost_->setMinimumWidth(0);
        favouriteHost_->setStyleSheet(QStringLiteral("#favouritesArea { background: transparent; border: none; }"));
        favouritesLayout_ = new QGridLayout(favouriteHost_);
        favouritesLayout_->setSpacing(8);
        favouritesLayout_->setContentsMargins(6, 6, 6, 6);
        favouritesLayout_->setAlignment(Qt::AlignTop | Qt::AlignHCenter);
        favouriteHost_->dropped = [this](const QString &path) { pin(path); };
        auto *favScroll = new InsetFavouritesScrollArea;
        favScroll->setWidgetResizable(true);
        favScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        // Match the centre: always reserve a vertical gutter, paint only
        // when the favourites actually overflow vertically.
        favScroll->setVerticalScrollBar(new ReservedGutterScrollBar(favScroll));
        favScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
        favScroll->enableScrollbarInset();
        favScroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; border: none; }"));
        favScroll->setFrameShape(QFrame::NoFrame);
        favScroll->setWidget(favouriteHost_);
        favScroll_ = favScroll;
        favColumn->addWidget(favScroll, 1);
        // Session actions belong below the favourites, outside the scrolling area.
        auto *sessionActions = new QHBoxLayout;
        sessionActions->setSpacing(6);
        const auto addSessionAction = [this, sessionActions](const QString &label, const QString &argument) {
            auto *button = new QPushButton(label);
            button->setToolTip(QStringLiteral("Open LXQt's session action dialog"));
            button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            // 021: Close the dashboard before opening LXQt's session dialog.
            // If lxqt-leave cannot start, restore the dashboard for retry.
            connect(button, &QPushButton::clicked, this, [this, argument]() {
                hide();
                const bool started = QProcess::startDetached(QStringLiteral("lxqt-leave"), {argument});
                if (!started) {
                    showDashboardSurface();
                    raise();
                    activateWindow();
                    search_->setFocus();
                }
            });
            sessionActions->addWidget(button);
        };
        addSessionAction(QStringLiteral("Log Out"), QStringLiteral("--logout"));
        addSessionAction(QStringLiteral("Restart"), QStringLiteral("--reboot"));
        addSessionAction(QStringLiteral("Shutdown"), QStringLiteral("--shutdown"));
        // Align the three session buttons with the favourites viewport,
        // not with the reserved vertical scrollbar gutter. The gutter
        // remains empty beside the buttons, whether scrolling is needed or not.
        sessionActions->addSpacing(favScroll->verticalScrollBar()->sizeHint().width());
        favColumn->addSpacing(6);
        favColumn->addLayout(sessionActions);
        columns->addLayout(favColumn, 3);

        // Centre: all applications on opening, filtered by selected category.
        auto *appColumn = new QVBoxLayout;
        appColumn->setSpacing(0);
        sectionTitle_ = new QLabel(QStringLiteral("All Applications"));
        sectionTitle_->setFont(sectionFont);
        appColumn->addWidget(sectionTitle_);
        auto *applicationsDivider = addHeadingDivider(appColumn, HeadingDivider::Section::Applications);
        applicationsDivider->alignLeftGapTo(favouritesDivider, favScroll->verticalScrollBar()); // 12px gap with a centred 1px rule.
        auto *scroll = new InsetFavouritesScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        // Always allocate the vertical scrollbar gutter, but draw the bar
        // only when there is content to scroll. This prevents column shifts
        // when switching between short and long application categories.
        scroll->setVerticalScrollBar(new ReservedGutterScrollBar(scroll));
        scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
        scroll->enableScrollbarInset();
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; }"));
        gridHost_ = new QWidget;
        gridHost_->setStyleSheet(QStringLiteral("background: transparent;"));
        grid_ = new QGridLayout(gridHost_);
        grid_->setSpacing(12);
        grid_->setContentsMargins(4, 4, 4, 4);
        grid_->setAlignment(Qt::AlignTop | Qt::AlignHCenter);
        scroll->setWidget(gridHost_);
        appScroll_ = scroll;
        appColumn->addWidget(scroll, 1);
        count_ = new QLabel;
        appColumn->addSpacing(6);
        appColumn->addWidget(count_);
        columns->addLayout(appColumn, 6);

        // Right: category navigation; All Applications is always available.
        auto *categoryColumn = new QVBoxLayout;
        categoryColumn->setSpacing(0);
        auto *categoryTitle = new QLabel(QStringLiteral("Categories"));
        categoriesTitle_ = categoryTitle;
        categoryTitle->setFont(sectionFont);
        categoryColumn->addWidget(categoryTitle);
        addHeadingDivider(categoryColumn, HeadingDivider::Section::Categories); // 12px gap with a centred 1px rule.
        categories_ = new QListWidget;
        categories_->setObjectName(QStringLiteral("categoryList"));
        categories_->setFont(sectionFont);
        categories_->setStyleSheet(QStringLiteral(
            "QListWidget#categoryList { color: white; background: transparent; border: none; outline: none; }"
            "QListWidget#categoryList::item { padding: 9px; background: transparent; border: none; }"
            "QListWidget#categoryList::item:hover { background: rgba(255,255,255,0.14); border-radius: 5px; }"
            "QListWidget#categoryList::item:selected { background: rgba(255,255,255,0.22); color: white; font-weight: bold; border-radius: 5px; }"));
        categoryColumn->addWidget(categories_, 1);
        columns->addLayout(categoryColumn, 2);
        // Hovering an actual category row selects it; empty viewport space
        // remains inert. No changes to the existing viewport event filter.
        categories_->setMouseTracking(true);
        categories_->viewport()->setMouseTracking(true);
        connect(categories_, &QListWidget::itemEntered, this,
                [this](QListWidgetItem *item) {
                    if (item && item != categories_->currentItem())
                        categories_->setCurrentItem(item);
                });
        connect(categories_, &QListWidget::currentItemChanged, this,
                [this](QListWidgetItem *item, QListWidgetItem *) {
                    selectedCategory_ = item ? item->data(Qt::UserRole).toString() : QString();
                    sectionTitle_->setText(selectedCategory_.isEmpty() ? QStringLiteral("All Applications") : item->text());
                    rebuildGrid();
                });
        rebuildCategories();
        // Search owns keyboard focus. Handle navigation on its event filter,
        // rather than transferring focus away from the typing field.
        search_->installEventFilter(this);
        connect(search_, &QLineEdit::textChanged, this, [this]() { rebuildGrid(); });
        reloadSectionHeadings();
        loadFavourites();
        rebuildFavourites();
        rebuildGrid();
        // Install event filters only after all widgets have been constructed and
        // Qt has completed any layout-driven reparenting during initialization.
        QTimer::singleShot(0, this, [this]() {
            appViewport_ = appScroll_->viewport();
            favViewport_ = favScroll_->viewport();
            categoryViewport_ = categories_->viewport();
            appViewport_->installEventFilter(this);
            favViewport_->installEventFilter(this);
            categoryViewport_->installEventFilter(this);
        });
    }
    bool eventFilter(QObject *watched, QEvent *event) override {
        // Observe actual pointer activity anywhere in the fullscreen Dashboard,
        // including its child widgets. A focus-induced launcher leave is NOT
        // proof of physical departure; a Dashboard mouse move or click is.
        if (isVisible() &&
            (event->type() == QEvent::MouseMove ||
             event->type() == QEvent::MouseButtonPress)) {
            auto *widget = qobject_cast<QWidget *>(watched);
            if (widget && (widget == this || isAncestorOf(widget))) {
                pointerUsedInDashboard_ = true;
            }
        }
        if (watched == search_ && event->type() == QEvent::KeyPress) {
            auto *key = static_cast<QKeyEvent *>(event);
            if (key->key() == Qt::Key_Escape) {
                hide();
                return true;
            }
            if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
                if (keyboardIndex_ >= 0 && keyboardIndex_ < visibleApps_.size()) {
                    const ApplicationEntry app = visibleApps_.at(keyboardIndex_);
                    // 020: Hide before starting the process, avoiding an X11 focus
                    // transition while the fullscreen dashboard is still mapped.
                    hide();
                    if (!launchApplication(app)) {
                        showDashboardSurface();
                        raise();
                        activateWindow();
                        search_->setFocus();
                    }
                }
                return true;
            }
            if (key->key() == Qt::Key_Down || key->key() == Qt::Key_Up ||
                key->key() == Qt::Key_Left || key->key() == Qt::Key_Right) {
                if (!visibleApps_.isEmpty()) {
                    const int cols = qMax(1, gridColumns_);
                    const int delta = key->key() == Qt::Key_Down ? cols :
                                      key->key() == Qt::Key_Up ? -cols :
                                      key->key() == Qt::Key_Right ? 1 : -1;
                    keyboardIndex_ = qBound(0, keyboardIndex_ + delta, visibleApps_.size() - 1);
                    updateKeyboardHighlight();
                }
                return true;
            }
        }
        // QListWidget fills the category column, including the unpainted area
        // beneath its last item. Only clicks in that empty viewport area close
        // the dashboard; item clicks keep their normal selection behaviour.
        // 017: Do not hide on press. Allow the corresponding release to be
        // processed before dismissing, avoiding an interrupted X11 click sequence.
        if (watched == categoryViewport_ &&
            (event->type() == QEvent::MouseButtonPress ||
             event->type() == QEvent::MouseButtonRelease)) {
            auto *mouse = static_cast<QMouseEvent *>(event);
            if (mouse->button() == Qt::LeftButton) {
                if (event->type() == QEvent::MouseButtonPress &&
                    categories_->itemAt(mouse->position().toPoint()) == nullptr) {
                    dismissOnCategoryRelease_ = true;
                    return true;
                }
                if (event->type() == QEvent::MouseButtonRelease && dismissOnCategoryRelease_) {
                    dismissOnCategoryRelease_ = false;
                    QTimer::singleShot(0, this, [this]() { if (isVisible()) hide(); });
                    return true;
                }
            }
        }
        if (event->type() == QEvent::Resize &&
            (watched == appViewport_ || watched == favViewport_)) {
            QTimer::singleShot(0, this, [this]() { updateTileGeometry(); });
        }
        return QWidget::eventFilter(watched, event);
    }
    // 023: A Wayland layer surface can stack above panel surfaces, unlike an
    // xdg-toplevel fullscreen window. X11 and builds without LayerShellQt
    // retain the existing fullscreen path. Configure before first show.
    void showDashboardSurface() {
#ifdef DASHBOARD_HAS_LAYER_SHELL
        if (QGuiApplication::platformName().startsWith(QStringLiteral("wayland")) &&
            !qEnvironmentVariableIsSet("LXQT_DASHBOARD_DISABLE_LAYER_SHELL")) {
            if (!layerShellConfigured_) {
                // Create the native QWidget window, but do not map it yet.
                // LayerShellQt attaches its shell role before first show.
                create();
                if (QWindow *native = windowHandle()) {
                    if (auto *layer = LayerShellQt::Window::get(native)) {
                        layer->setScope(QStringLiteral("lxqt-dashboard"));
                        layer->setLayer(LayerShellQt::Window::LayerOverlay);
                        QFlags<LayerShellQt::Window::Anchor> anchors(LayerShellQt::Window::AnchorTop);
                        anchors |= LayerShellQt::Window::AnchorBottom;
                        anchors |= LayerShellQt::Window::AnchorLeft;
                        anchors |= LayerShellQt::Window::AnchorRight;
                        layer->setAnchors(anchors);
                        layer->setExclusiveZone(-1);
                        layer->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityExclusive);
                        dashboardKeepOnDismiss(layer, 0);
                        layerShellConfigured_ = true;
                    }
                }
            }
            if (layerShellConfigured_) {
                // Do not use showFullScreen(): layer-shell is not xdg-toplevel.
                // All four anchors and the default zero desired size let the
                // compositor fill the entire output, including the panel area.
                show();
                return;
            }
        }
#endif
        showFullScreen();
    }
    void open() {
        reloadMenu();
        search_->clear();
        categories_->setCurrentRow(0);
        rebuildCategories();
        rebuildFavourites();
        rebuildGrid();
        pointerUsedInDashboard_ = false;
        dismissOnBackgroundRelease_ = false;
        dismissOnCategoryRelease_ = false;
        // Enable movement delivery on all current child widgets. The menu
        // rebuild above can recreate application tiles on each opening.
        setMouseTracking(true);
        for (QWidget *child : findChildren<QWidget *>())
            child->setMouseTracking(true);
        showDashboardSurface();
        raise(); activateWindow();
        keyboardIndex_ = visibleApps_.isEmpty() ? -1 : 0;
        updateKeyboardHighlight();
        search_->setFocus();
    }
protected:
    void hideEvent(QHideEvent *event) override {
        QWidget::hideEvent(event);
        if (onDashboardHidden) onDashboardHidden(pointerUsedInDashboard_);
    }
    void keyPressEvent(QKeyEvent *event) override {
        if (event->key() == Qt::Key_Escape) { hide(); return; }
        QWidget::keyPressEvent(event);
    }
    void mousePressEvent(QMouseEvent *event) override {
        if (event->button() == Qt::LeftButton) {
            dismissOnBackgroundRelease_ = true;
            event->accept();
            return;
        }
        QWidget::mousePressEvent(event);
    }
    void mouseReleaseEvent(QMouseEvent *event) override {
        if (event->button() == Qt::LeftButton && dismissOnBackgroundRelease_) {
            dismissOnBackgroundRelease_ = false;
            // Defer hiding until the release event has returned to Qt.
            QTimer::singleShot(0, this, [this]() { if (isVisible()) hide(); });
            event->accept();
            return;
        }
        QWidget::mouseReleaseEvent(event);
    }
private:
    bool dismissOnBackgroundRelease_ = false;
    bool dismissOnCategoryRelease_ = false;
    bool pointerUsedInDashboard_ = false;
    void loadFavourites() {
        QSettings config(QStringLiteral("LXQt"), QStringLiteral("Dashboard"));
        favourites_ = config.value(QStringLiteral("favourites")).toStringList();
        favourites_.removeDuplicates();
    }
    void saveFavourites() {
        QSettings config(QStringLiteral("LXQt"), QStringLiteral("Dashboard"));
        config.setValue(QStringLiteral("favourites"), favourites_);
        config.sync();
    }
    void pin(const QString &path) {
        if (favourites_.contains(path)) return;
        const auto it = std::find_if(apps_.cbegin(), apps_.cend(), [&](const auto &a) { return a.path == path; });
        if (it == apps_.cend()) return;
        favourites_.append(path);
        saveFavourites(); requestFavouriteRefresh(); requestGridRefresh();
    }
    void unpin(const QString &path) {
        favourites_.removeAll(path);
        saveFavourites(); requestFavouriteRefresh(); requestGridRefresh();
    }
    void moveFavourite(const QString &source, const QString &target) {
        if (source == target) return;
        if (!favourites_.contains(source)) { pin(source); }
        const int from = favourites_.indexOf(source);
        const int to = favourites_.indexOf(target);
        if (from < 0 || to < 0) return;
        favourites_.move(from, to);
        saveFavourites(); requestFavouriteRefresh();
    }
    void requestGridRefresh() {
        if (favouriteDragActive) { gridRefreshPending_ = true; return; }
        rebuildGrid();
    }
    void requestFavouriteRefresh() {
        if (favouriteDragActive) { favouriteRefreshPending_ = true; return; }
        rebuildFavourites();
    }
    void finishFavouriteDrag() {
        if (!favouriteRefreshPending_ && !gridRefreshPending_) return;
        const bool updateFavourites = favouriteRefreshPending_;
        const bool updateGrid = gridRefreshPending_;
        favouriteRefreshPending_ = false;
        gridRefreshPending_ = false;
        // The source AppButton is still returning from mouseMoveEvent.
        // Defer destruction until that handler has unwound.
        QTimer::singleShot(0, this, [this, updateFavourites, updateGrid]() {
            if (updateFavourites) rebuildFavourites();
            if (updateGrid) rebuildGrid();
        });
    }
    void rebuildFavourites() {
        while (auto *item = favouritesLayout_->takeAt(0)) {
            if (item->widget()) delete item->widget();
            delete item;
        }
        int favouriteIndex = 0;
        for (const auto &path : favourites_) {
            const auto it = std::find_if(apps_.cbegin(), apps_.cend(), [&](const auto &a) { return a.path == path; });
            if (it == apps_.cend()) continue;
            const ApplicationEntry app = *it;
            auto *button = makeAppButton(app);
            configureTile(button, app);
            button->setAcceptDrops(true);
            button->dropped = [this](const QString &source, const QString &target) { moveFavourite(source, target); };
            favouritesLayout_->addWidget(button, favouriteIndex / 3, favouriteIndex % 3);
            ++favouriteIndex;
        }
        updateTileGeometry();
    }
    AppButton *makeAppButton(const ApplicationEntry &app) {
        auto *button = new AppButton(app.name, app.path);
        button->setObjectName(QStringLiteral("appButton"));
        // Apply the tile hover rules directly to the button. The scroll
        // area's child widgets have their own stylesheets, so relying on
        // the dashboard ancestor's selector did not reliably style tiles.
        button->setStyleSheet(QStringLiteral(
            "QPushButton { color: white; border: 0px; border-radius: 6px;"
            " padding: 2px; background-color: transparent; }"
            "QPushButton:hover { background-color: rgba(255,255,255,0.14); }"
            "QPushButton:pressed { background-color: rgba(255,255,255,0.20); }"
            "QPushButton[keyboardSelected=\"true\"] { background-color: rgba(255,255,255,0.22); border: 1px solid rgba(255,255,255,0.65); }"));
        button->setAttribute(Qt::WA_Hover, true);
        button->setIcon(QIcon::fromTheme(app.icon, QIcon::fromTheme(QStringLiteral("application-x-executable"))));
        button->setIconSize(QSize(40, 40));
        button->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(button, &QPushButton::customContextMenuRequested, this, [this, button, app](const QPoint &pos) {
            QMenu menu;
            const bool pinned = favourites_.contains(app.path);
            QAction *action = menu.addAction(pinned ? QStringLiteral("Remove from Favourites")
                                                     : QStringLiteral("Add to Favourites"));
            if (menu.exec(button->mapToGlobal(pos)) == action) {
                if (pinned) unpin(app.path); else pin(app.path);
            }
        });
        button->dragFinished = [this]() { finishFavouriteDrag(); };
        connect(button, &QPushButton::clicked, this, [this, app]() {
            // 020: Unmap the dashboard before process startup can change focus.
            // Restore the same dashboard if the desktop-file launch fails.
            hide();
            const bool started = launchApplication(app);
            if (!started) {
                showDashboardSurface();
                raise();
                activateWindow();
                search_->setFocus();
            }
        });
        return button;
    }
    void reloadMenu() {
        const MenuCatalog catalog = discoverApplications();
        apps_ = catalog.applications;
        menuCategories_ = catalog.categories;
    }
    void rebuildCategories() {
        categories_->blockSignals(true);
        categories_->clear();
        auto *all = new QListWidgetItem(QStringLiteral("All Applications"), categories_);
        all->setData(Qt::UserRole, QString());
        for (const auto &category : menuCategories_) {
            auto *item = new QListWidgetItem(category.second, categories_);
            item->setData(Qt::UserRole, category.first);
        }
        categories_->setCurrentRow(0);
        selectedCategory_.clear();
        sectionTitle_->setText(QStringLiteral("All Applications"));
        categories_->blockSignals(false);
    }
    void configureTile(AppButton *button, const ApplicationEntry &app) {
        button->setText(QString());
        auto *tile = new QVBoxLayout(button);
        tile->setContentsMargins(4, 5, 4, 4);
        tile->setSpacing(3);
        auto *image = new QLabel;
        image->setAttribute(Qt::WA_TransparentForMouseEvents);
        image->setAlignment(Qt::AlignCenter);
        const QPixmap applicationIcon = button->icon().pixmap(QSize(42, 42));
        image->setPixmap(applicationIcon);
        button->setDragIcon(applicationIcon);
        button->setIcon(QIcon());
        auto *caption = new QLabel(app.name);
        caption->setAttribute(Qt::WA_TransparentForMouseEvents);
        caption->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
        caption->setWordWrap(true);
        caption->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
        tile->addWidget(image, 0, Qt::AlignHCenter);
        tile->addWidget(caption, 1);
        button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    }
    void updateTileGeometry() {
        if (!appScroll_ || !favScroll_ || favouriteDragActive) return;
        const int favWidth = favScroll_->viewport()->width();
        const QMargins fm = favouritesLayout_->contentsMargins();
        const int favGap = favouritesLayout_->horizontalSpacing();
        const int favSide = qMax(40, (favWidth - fm.left() - fm.right() - 2 * favGap - 4) / 3);
        for (int i = 0; i < favouritesLayout_->count(); ++i)
            if (auto *w = favouritesLayout_->itemAt(i)->widget()) w->setFixedSize(favSide, favSide);

        const int viewport = appScroll_->viewport()->width();
        const QMargins gm = grid_->contentsMargins();
        const int available = qMax(1, viewport - gm.left() - gm.right() - 4);
        const int gap = grid_->horizontalSpacing();
        const int cols = qMax(1, (available + gap) / (120 + gap));
        const int side = qMax(40, qMin(160, (available - (cols - 1) * gap) / cols));
        if (cols != gridColumns_) {
            gridColumns_ = cols;
            QList<QWidget *> tiles;
            while (auto *item = grid_->takeAt(0)) {
                if (item->widget()) tiles.append(item->widget());
                delete item;
            }
            for (int i = 0; i < tiles.size(); ++i)
                grid_->addWidget(tiles.at(i), i / cols, i % cols);
        }
        for (int i = 0; i < grid_->count(); ++i)
            if (auto *w = grid_->itemAt(i)->widget()) w->setFixedSize(side, side);
    }
    void updateKeyboardHighlight() {
        for (int i = 0; i < grid_->count(); ++i) {
            auto *button = qobject_cast<QPushButton *>(grid_->itemAt(i)->widget());
            if (!button) continue;
            button->setProperty("keyboardSelected", i == keyboardIndex_);
            button->style()->unpolish(button);
            button->style()->polish(button);
            button->update();
        }
        if (keyboardIndex_ >= 0 && keyboardIndex_ < grid_->count()) {
            if (auto *widget = grid_->itemAt(keyboardIndex_)->widget())
                appScroll_->ensureWidgetVisible(widget, 8, 8);
        }
    }
    void rebuildGrid() {
        while (QLayoutItem *item = grid_->takeAt(0)) {
            if (item->widget()) delete item->widget();
            delete item;
        }
        int index = 0;
        visibleApps_.clear();
        const QString filter = search_->text().trimmed();
        for (const auto &app : apps_) {
            if (!app.name.contains(filter, Qt::CaseInsensitive)) continue;
            if (filter.isEmpty() && !selectedCategory_.isEmpty() &&
                !std::any_of(app.categories.cbegin(), app.categories.cend(),
                    [this](const QString &key) {
                        return key == selectedCategory_ ||
                               key.startsWith(selectedCategory_ + QLatin1Char('/'));
                    })) continue;
            auto *button = makeAppButton(app);
            configureTile(button, app);
            visibleApps_.append(app);
            grid_->addWidget(button, index / qMax(1, gridColumns_), index % qMax(1, gridColumns_));
            ++index;
        }
        count_->setText(QStringLiteral("%1 applications").arg(index));
        updateTileGeometry();
        keyboardIndex_ = visibleApps_.isEmpty() ? -1 : 0;
        updateKeyboardHighlight();
    }
    QList<ApplicationEntry> visibleApps_;
    int keyboardIndex_ = -1;
    QList<ApplicationEntry> apps_;
    QList<QPair<QString, QString>> menuCategories_;
    QLineEdit *search_ = nullptr;
    QLabel *favouritesTitle_ = nullptr;
    QLabel *categoriesTitle_ = nullptr;
    QWidget *gridHost_ = nullptr;
    QScrollArea *appScroll_ = nullptr;
    QScrollArea *favScroll_ = nullptr;
    int gridColumns_ = 1;
    QGridLayout *grid_ = nullptr;
    QLabel *count_ = nullptr;
    QLabel *sectionTitle_ = nullptr;
    QListWidget *categories_ = nullptr;
    QWidget *appViewport_ = nullptr;
    QWidget *favViewport_ = nullptr;
    QWidget *categoryViewport_ = nullptr;
    QString selectedCategory_;
    FavouriteDropArea *favouriteHost_ = nullptr;
    QGridLayout *favouritesLayout_ = nullptr;
    QStringList favourites_;
    bool favouriteRefreshPending_ = false;
    bool gridRefreshPending_ = false;
};

// Stage 8.1: one manager per panel process. D-Bus arbitrates between processes.
// All widgets call the manager, never DashboardWindow::open() directly.
class DashboardManager final : public QObject {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.lxqt.Dashboard")
public:
    explicit DashboardManager(QObject *parent = nullptr) : QObject(parent) {}

    // Only the owner of the session-wide Dashboard service may register
    // a global key. Otherwise each panel process could claim the same key.
    void updateShortcutRegistration() {
#ifdef DASHBOARD_HAS_KGLOBALACCEL
        if (QGuiApplication::platformName() != QStringLiteral("xcb") && ownsService_) {
            if (!kdeShortcutAction_) {
                kdeShortcutAction_ = new QAction(QStringLiteral("Toggle LXQt Dashboard"), this);
                kdeShortcutAction_->setObjectName(QStringLiteral("toggle-dashboard"));
                kdeShortcutAction_->setProperty("componentName", QStringLiteral("org.lxqt.Dashboard"));
                connect(kdeShortcutAction_, &QAction::triggered, this, [this]() { requestToggle(); });
            }
            // Register the action without assigning a Dashboard-owned key sequence.
            // The desktop shortcut manager owns the user's shortcut selection.
            KGlobalAccel::self()->setGlobalShortcut(kdeShortcutAction_, {});
        }
#endif
#ifdef DASHBOARD_HAS_LXQT_GLOBALKEYS
        if (QGuiApplication::platformName() != QStringLiteral("xcb")) return;
        if (!ownsService_) return;
        auto *client = GlobalKeyShortcut::Client::instance();
        if (!client || !client->isDaemonPresent()) {
            return;
        }
        if (!shortcutAction_) {
            shortcutAction_ = client->addAction(QString(),
                QStringLiteral("/dashboard/toggle"),
                QStringLiteral("Show/hide LXQt Dashboard"), this);
            if (!shortcutAction_) {
                return;
            }
            connect(shortcutAction_, &GlobalKeyShortcut::Action::activated,
                    this, [this]() { requestToggle(); });
        }
#endif
    }

public:

    void ensureService() {
        if (ownsService_) return;
        auto bus = QDBusConnection::sessionBus();
        if (!bus.isConnected()) {
            qWarning() << "Dashboard: session D-Bus unavailable; local coordination only";
            return;
        }
        ownsService_ = bus.registerService(QStringLiteral("org.lxqt.Dashboard"));
        if (ownsService_ && !bus.registerObject(QStringLiteral("/org/lxqt/Dashboard"), this,
                                                  QDBusConnection::ExportAllSlots)) {
            bus.unregisterService(QStringLiteral("org.lxqt.Dashboard"));
            ownsService_ = false;
            qWarning() << "Dashboard: unable to export D-Bus manager";
        }
        if (ownsService_) updateShortcutRegistration();
    }

    void add(DashboardWindow *window) {
        ensureService();
        windows_.append(window);
        connect(window, &QObject::destroyed, this, [this, window]() {
            windows_.removeAll(window);
            if (active_ == window) active_ = nullptr;
            if (windows_.isEmpty() && ownsService_) {
                auto bus = QDBusConnection::sessionBus();
                bus.unregisterObject(QStringLiteral("/org/lxqt/Dashboard"));
                bus.unregisterService(QStringLiteral("org.lxqt.Dashboard"));
                ownsService_ = false;
#ifdef DASHBOARD_HAS_KGLOBALACCEL
                if (kdeShortcutAction_) {
                    delete kdeShortcutAction_;
                    kdeShortcutAction_ = nullptr;
                }
#endif
#ifdef DASHBOARD_HAS_LXQT_GLOBALKEYS
                if (shortcutAction_) {
                    GlobalKeyShortcut::Client::instance()->removeAction(
                        QStringLiteral("/dashboard/toggle"));
                    shortcutAction_ = nullptr;
                }
#endif
            }
        });
    }
    void requestShow() { request(QStringLiteral("Show")); }
    void requestHide() { request(QStringLiteral("Hide")); }
    void requestToggle() { request(QStringLiteral("Toggle")); }

public slots:
    void Show() { showLocal(); }
    void Hide() { hideLocal(); }
    void Toggle() { if (active_ && active_->isVisible()) hideLocal(); else showLocal(); }

private:
    void request(const QString &method) {
        ensureService(); // May acquire ownership if a previous panel exited.
        if (ownsService_ || !QDBusConnection::sessionBus().isConnected()) {
            if (method == QStringLiteral("Show")) Show();
            else if (method == QStringLiteral("Hide")) Hide();
            else Toggle();
            return;
        }
        // Another panel process owns the manager. Forward instead of opening
        // a second fullscreen window. D-Bus serializes calls at the owner.
        QDBusInterface remote(QStringLiteral("org.lxqt.Dashboard"),
                              QStringLiteral("/org/lxqt/Dashboard"),
                              QStringLiteral("org.lxqt.Dashboard"));
        remote.setTimeout(1500);
        const QDBusMessage result = remote.call(method);
        if (result.type() == QDBusMessage::ErrorMessage)
            qWarning() << "Dashboard: remote activation failed:" << result.errorMessage();
    }
    void showLocal() {
        if (active_ && active_->isVisible()) {
            active_->raise();
            active_->activateWindow();
            return;
        }
        DashboardWindow *target = nullptr;
        for (const QPointer<DashboardWindow> &window : windows_) {
            if (window) {
                if (!target) target = window;
                if (window->isVisible()) { target = window; break; }
            }
        }
        if (!target) return;
        for (const QPointer<DashboardWindow> &window : windows_)
            if (window && window != target && window->isVisible()) window->hide();
        active_ = target;
        target->open();
    }
    void hideLocal() {
        for (const QPointer<DashboardWindow> &window : windows_)
            if (window && window->isVisible()) window->hide();
        active_ = nullptr;
    }
    QList<QPointer<DashboardWindow>> windows_;
    QPointer<DashboardWindow> active_;
    bool ownsService_ = false;
#ifdef DASHBOARD_HAS_KGLOBALACCEL
    QAction *kdeShortcutAction_ = nullptr;
#endif
#ifdef DASHBOARD_HAS_LXQT_GLOBALKEYS
    GlobalKeyShortcut::Action *shortcutAction_ = nullptr;
#endif
};

static DashboardManager *dashboardManager() {
    static DashboardManager *manager = new DashboardManager(qApp);
    return manager;
}

// Stage 9: panel launcher icons preserve their original aspect ratio.
// In icon-only mode the launcher is painted into the full available panel
// rectangle rather than Qt's default square QPushButton icon slot.
class DashboardLauncherButton final : public QPushButton {

public:
    explicit DashboardLauncherButton(QWidget *parent = nullptr) : QPushButton(parent) {
        // Retain the X11 pointer fallback used to recover missed hover events.
        pointerFallbackTimer_.setInterval(200);
        connect(&pointerFallbackTimer_, &QTimer::timeout, this, [this]() {
            if (!isVisible()) return;
            const QPoint cursor = QCursor::pos();
            const QRect bounds(mapToGlobal(QPoint(0, 0)), size());
            const bool physicallyInside = bounds.contains(cursor);
            const bool qtInside = underMouse();
            // X11 fallback: recognise a genuine outside-to-inside transition
            // when Qt has failed to deliver its normal enter event.
            // Do not synthesise an entry on the very first sample.
            if (QGuiApplication::platformName() == QStringLiteral("xcb")
                && pointerSampleValid_ && !physicallyInside && lastPhysicallyInside_) {
                if (fallbackHoverPending_) {
                    hoverTimer_.stop();
                    fallbackHoverPending_ = false;
                }
                // A physical departure after the Dashboard has closed is a
                // legitimate rearm even when Qt never sent enter/leave.
                if (hoverConsumed_ && !(dashboardVisible && dashboardVisible())) {
                    hoverConsumed_ = false;
                    enteredAfterClose_ = false;
                }
            }
            if (QGuiApplication::platformName() == QStringLiteral("xcb")
                && pointerSampleValid_ && physicallyInside && !lastPhysicallyInside_
                && !qtInside && hoverEnabled_ && !hoverConsumed_
                && !(dashboardVisible && dashboardVisible())
                && QApplication::widgetAt(cursor) == this) {
                if (!hoverTimer_.isActive()) {
                    fallbackHoverPending_ = true;
                    hoverTimer_.start(hoverDelayMs_);
                }
            }
            pointerSampleValid_ = true;
            lastPhysicallyInside_ = physicallyInside;
        });
        pointerFallbackTimer_.start();
        hoverTimer_.setSingleShot(true);
        connect(&hoverTimer_, &QTimer::timeout, this, [this]() {
            const bool fallbackValid = fallbackHoverPending_
                && isVisible()
                && QRect(mapToGlobal(QPoint(0, 0)), size()).contains(QCursor::pos())
                && QApplication::widgetAt(QCursor::pos()) == this
                && !(dashboardVisible && dashboardVisible());
            if (hoverEnabled_ && !hoverConsumed_ && (underMouse() || fallbackValid) && hoverActivated) {
                fallbackHoverPending_ = false;
                hoverConsumed_ = true;
                enteredAfterClose_ = false;
                // Opening the fullscreen Dashboard will itself generate a leave.
                // That leave must not rearm the launcher.
                hoverActivated();
            } else {
                fallbackHoverPending_ = false;
            }
        });
    }

    std::function<void()> hoverActivated;
    std::function<bool()> dashboardVisible;
    void dashboardClosed(bool pointerUsedInside) {
        hoverTimer_.stop();
        fallbackHoverPending_ = false;
        // Do not rearm synchronously on hide. Under Wayland, hiding the
        // fullscreen window can deliver a synthetic enter to the launcher a
        // few milliseconds later. Clearing suppression here would cause an
        // immediate, unintended second hover activation after a keyboard
        // launch (even when Qt reported incidental pointer activity).
        if (hoverConsumed_ && pointerUsedInside) {
            QTimer::singleShot(40, this, [this]() {
                if (!hoverConsumed_) return;
                if (dashboardVisible && dashboardVisible()) return;
                if (underMouse()) {
                    // The pointer is still over the launcher: require an
                    // actual leave before allowing another hover activation.
                    return;
                }
                // The pointer really is away (e.g. after clicking a tile or
                // empty Dashboard space). The next enter is a fresh hover.
                hoverConsumed_ = false;
                enteredAfterClose_ = false;
            });
        }
    }
    void setHoverActivation(bool enabled, int delayMs) {
        hoverTimer_.stop();
        fallbackHoverPending_ = false;
        hoverEnabled_ = enabled;
        hoverDelayMs_ = qBound(0, delayMs, 1000);
        if (!enabled) { hoverConsumed_ = false; enteredAfterClose_ = false; }
    }

    void setLauncherIcon(const QString &path, bool enabled) {
        path_ = enabled ? path : QString();
        original_ = QPixmap();
        if (!path_.isEmpty()) {
            QImageReader reader(path_);
            reader.setAutoTransform(true);
            const QImage image = reader.read();
            if (!image.isNull()) original_ = QPixmap::fromImage(image);
        }
        setIcon(path_.isEmpty() ? QIcon() : QIcon(path_));
        updateGeometry();
        scheduleWidthUpdate();
        update();
    }

    void refreshLauncherGeometry() { scheduleWidthUpdate(); }

    QSize sizeHint() const override {
        if (!iconOnly()) return QPushButton::sizeHint();
        const QSize natural = iconDimensions();
        if (!natural.isValid()) return QPushButton::sizeHint();
        // Use the panel allocation, not QPushButton's square icon hint.
        const int h = qMax(1, height() > 1 ? height() :
                           (parentWidget() ? parentWidget()->height() : QPushButton::sizeHint().height()));
        const int innerH = qMax(1, h - 4);
        return QSize(qMax(8, qRound(double(natural.width()) * innerH / natural.height()) + 4), h);
    }

protected:
    void enterEvent(QEnterEvent *event) override {
        QPushButton::enterEvent(event);
        fallbackHoverPending_ = false;
        const bool dashboardOpen = dashboardVisible && dashboardVisible();
        if (hoverConsumed_ && !dashboardOpen) {
            // A post-close enter is not itself an activation. It establishes
            // that a subsequent leave can be a genuine user departure.
            enteredAfterClose_ = true;
        }
        if (hoverEnabled_ && !hoverConsumed_ && !dashboardOpen) {
            hoverTimer_.start(hoverDelayMs_);
        }
    }
    void leaveEvent(QEvent *event) override {
        hoverTimer_.stop();
        fallbackHoverPending_ = false;
        // Never rearm on the leave caused by opening the fullscreen window.
        // A leave after a post-close enter is evaluated on the next event-loop
        // iteration, after Qt has updated widget visibility and hover state.
        if (hoverConsumed_ && enteredAfterClose_) {
            QTimer::singleShot(0, this, [this]() {
                if (!hoverConsumed_ || !enteredAfterClose_) return;
                if (dashboardVisible && dashboardVisible()) {
                    return;
                }
                if (underMouse()) {
                    return;
                }
                hoverConsumed_ = false;
                enteredAfterClose_ = false;
            });
        }
        QPushButton::leaveEvent(event);
    }
    void mousePressEvent(QMouseEvent *event) override {
        QPushButton::mousePressEvent(event);
    }
    void hideEvent(QHideEvent *event) override {
        hoverTimer_.stop();
        fallbackHoverPending_ = false;
        QPushButton::hideEvent(event);
    }
    void showEvent(QShowEvent *event) override {
        QPushButton::showEvent(event);
        if (parentWidget() && watchedParent_ != parentWidget()) {
            if (watchedParent_) watchedParent_->removeEventFilter(this);
            watchedParent_ = parentWidget();
            watchedParent_->installEventFilter(this);
        }
        scheduleWidthUpdate();
    }

    bool eventFilter(QObject *watched, QEvent *event) override {
        if (watched == watchedParent_ && event->type() == QEvent::Resize)
            scheduleWidthUpdate();
        return QPushButton::eventFilter(watched, event);
    }

    void paintEvent(QPaintEvent *event) override {
        if (!iconOnly()) {
            // Retain native Qt rendering when button text is enabled.
            // Icon size is still updated proportionally in resizeEvent.
            QPushButton::paintEvent(event);
            return;
        }
        QPainter painter(this);
        const QSize natural = iconDimensions();
        if (!natural.isValid()) return;
        const QRect available = rect().adjusted(2, 2, -2, -2);
        if (available.isEmpty()) return;
        const QSize fitted = natural.scaled(available.size(), Qt::KeepAspectRatio);
        const QRect destination(QPoint(available.center().x() - fitted.width() / 2,
                                      available.center().y() - fitted.height() / 2), fitted);
        if (!original_.isNull()) {
            painter.setRenderHint(QPainter::SmoothPixmapTransform);
            painter.drawPixmap(destination, original_);
        } else {
            // SVGs and icon formats handled by Qt's icon engine.
            icon().paint(&painter, destination, Qt::AlignCenter,
                         isEnabled() ? QIcon::Normal : QIcon::Disabled);
        }
    }

    void resizeEvent(QResizeEvent *event) override {
        QPushButton::resizeEvent(event);
        scheduleWidthUpdate();
        if (!iconOnly() && !icon().isNull()) {
            const QSize natural = iconDimensions();
            if (natural.isValid()) {
                const int maxH = qMax(1, height() - 6);
                const QSize fitted = natural.scaled(QSize(qMax(1, width() / 2), maxH), Qt::KeepAspectRatio);
                setIconSize(fitted);
            }
        }
    }

private:
    void scheduleWidthUpdate() {
        if (widthUpdatePending_) return;
        widthUpdatePending_ = true;
        QTimer::singleShot(0, this, [this]() {
            widthUpdatePending_ = false;
            if (!iconOnly()) {
                setMinimumWidth(0);
                setMaximumWidth(QWIDGETSIZE_MAX);
                setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
                updateGeometry();
                return;
            }
            const QSize natural = iconDimensions();
            if (!natural.isValid()) return;
            // The button height is the panel's usable cross-axis allocation.
            // Derive the required width from it, rather than a square icon slot.
            const int panelH = qMax(1, height() > 1 ? height() :
                                   (parentWidget() ? parentWidget()->height() : 24));
            const int innerH = qMax(1, panelH - 4);
            const int requiredWidth = qMax(8, qRound(double(natural.width()) * innerH / natural.height()) + 4);
            setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Expanding);
            if (minimumWidth() != requiredWidth || maximumWidth() != requiredWidth)
                setFixedWidth(requiredWidth);
            updateGeometry();
        });
    }
    bool iconOnly() const { return text().isEmpty() && !icon().isNull(); }
    QSize iconDimensions() const {
        if (!original_.isNull()) return original_.size();
        if (!icon().isNull()) return icon().actualSize(QSize(512, 512));
        return QSize();
    }
    QString path_;
    QPixmap original_;
    QPointer<QWidget> watchedParent_;
    bool widthUpdatePending_ = false;
    bool hoverEnabled_ = false;
    bool hoverConsumed_ = false;
    bool enteredAfterClose_ = false;
    int hoverDelayMs_ = 250;
    QTimer hoverTimer_{this};
    QTimer pointerFallbackTimer_{this};
    bool fallbackHoverPending_ = false;
    bool pointerSampleValid_ = false;
    bool lastPhysicallyInside_ = false;
};

// Stage 8: the settings dialog is a native LXQt panel plugin configuration dialog.
// Settings not yet wired into the dashboard are visibly marked as pending.
class DashboardPlugin final : public ILXQtPanelPlugin {
public:
    explicit DashboardPlugin(const ILXQtPanelPluginStartupInfo &info)
        : ILXQtPanelPlugin(info), button_(new DashboardLauncherButton), window_(new DashboardWindow) {
        dashboardManager()->add(window_);
        button_->setToolTip(QStringLiteral("Open LXQt Dashboard"));
        button_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
        QObject::connect(button_, &QPushButton::clicked, [this]() { toggle(); });
        button_->hoverActivated = []() { dashboardManager()->requestShow(); };
        button_->dashboardVisible = [this]() { return window_ && window_->isVisible(); };
        window_->onDashboardHidden = [this](bool pointerUsedInside) {
            button_->dashboardClosed(pointerUsedInside);
        };
        applyButtonSettings();
    }
    ~DashboardPlugin() override { delete window_; }
    QString themeId() const override { return QStringLiteral("Dashboard"); }
    QWidget *widget() override { return button_; }
    Flags flags() const override { return HaveConfigDialog; }
    void activated(ActivationReason reason) override { if (reason == Trigger) toggle(); }
    void settingsChanged() override { applyButtonSettings(); }

    QDialog *configureDialog() override {
        auto *dialog = new QDialog;
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(QStringLiteral("Dashboard Settings"));
        dialog->setMinimumWidth(580);
        auto *root = new QVBoxLayout(dialog);
        QSettings config(QStringLiteral("LXQt"), QStringLiteral("DashboardWidget"));

        auto *general = new QGroupBox(QStringLiteral("General"), dialog);
        auto *form = new QFormLayout(general);
        auto *iconEnabled = new QCheckBox(QStringLiteral("Icon:"));
        auto *iconPath = new QLineEdit;
        iconEnabled->setChecked(config.value(QStringLiteral("button/iconEnabled"), false).toBool());
        iconPath->setText(config.value(QStringLiteral("button/iconPath"), QString()).toString());
        auto *iconBrowse = new QToolButton;
        iconBrowse->setText(QStringLiteral("Browse…"));
        auto *iconRow = new QWidget;
        auto *iconLayout = new QHBoxLayout(iconRow);
        iconLayout->setContentsMargins(0, 0, 0, 0);
        iconLayout->addWidget(iconPath);
        iconLayout->addWidget(iconBrowse);
        form->addRow(iconEnabled, iconRow);
        QObject::connect(iconEnabled, &QCheckBox::toggled, iconPath, &QWidget::setEnabled);
        QObject::connect(iconEnabled, &QCheckBox::toggled, iconBrowse, &QWidget::setEnabled);
        iconPath->setEnabled(iconEnabled->isChecked());
        iconBrowse->setEnabled(iconEnabled->isChecked());
        QObject::connect(iconBrowse, &QToolButton::clicked, dialog, [dialog, iconPath]() {
            const QString file = QFileDialog::getOpenFileName(dialog, QStringLiteral("Choose button icon"),
                iconPath->text(), QStringLiteral("Images (*.svg *.png *.jpg *.jpeg *.webp);;All files (*)"));
            if (!file.isEmpty()) iconPath->setText(file);
        });

        auto *textEnabled = new QCheckBox(QStringLiteral("Button text:"));
        auto *buttonText = new QLineEdit;
        textEnabled->setChecked(config.value(QStringLiteral("button/textEnabled"), true).toBool());
        buttonText->setText(config.value(QStringLiteral("button/text"), QStringLiteral("Dashboard")).toString());
        form->addRow(textEnabled, buttonText);
        QObject::connect(textEnabled, &QCheckBox::toggled, buttonText, &QWidget::setEnabled);
        buttonText->setEnabled(textEnabled->isChecked());

        auto *fontEnabled = new QCheckBox(QStringLiteral("Custom font size:"));
        auto *fontSize = new QSpinBox;
        fontSize->setRange(6, 48);
        fontSize->setSuffix(QStringLiteral(" pt"));
        fontEnabled->setChecked(config.value(QStringLiteral("button/fontEnabled"), false).toBool());
        fontSize->setValue(config.value(QStringLiteral("button/fontSize"), 11).toInt());
        form->addRow(fontEnabled, fontSize);
        QObject::connect(fontEnabled, &QCheckBox::toggled, fontSize, &QWidget::setEnabled);
        fontSize->setEnabled(fontEnabled->isChecked());

        auto *hoverEnabled = new QCheckBox(QStringLiteral("Open Dashboard on mouse hover"));
        hoverEnabled->setChecked(config.value(QStringLiteral("hover/enabled"), false).toBool());
        form->addRow(hoverEnabled);
        auto *hoverDelay = new QSpinBox;
        hoverDelay->setRange(0, 1000);
        hoverDelay->setSingleStep(50);
        hoverDelay->setSuffix(QStringLiteral(" ms"));
        hoverDelay->setValue(config.value(QStringLiteral("hover/delay"), 250).toInt());
        hoverDelay->setEnabled(hoverEnabled->isChecked());
        QObject::connect(hoverEnabled, &QCheckBox::toggled, hoverDelay, &QWidget::setEnabled);
        form->addRow(QStringLiteral("Hover activation delay:"), hoverDelay);

        auto *delayEnabled = new QCheckBox(QStringLiteral("Auto-select after:"));
        auto *delay = new QSpinBox;
        delay->setRange(0, 2000);
        delay->setSingleStep(50);
        delay->setSuffix(QStringLiteral(" ms"));
        delayEnabled->setChecked(config.value(QStringLiteral("category/delayEnabled"), false).toBool());
        delay->setValue(config.value(QStringLiteral("category/delay"), 150).toInt());
        form->addRow(delayEnabled, delay);
        QObject::connect(delayEnabled, &QCheckBox::toggled, delay, &QWidget::setEnabled);
        delay->setEnabled(delayEnabled->isChecked());
        form->addRow(new QLabel(QStringLiteral("Category delay is saved but not applied yet.")));
        auto *favouritesHeading = new QLineEdit;
        favouritesHeading->setText(config.value(QStringLiteral("headings/favourites"),
            QStringLiteral("Favourites")).toString());
        form->addRow(QStringLiteral("Favourites heading:"), favouritesHeading);
        auto *categoriesHeading = new QLineEdit;
        categoriesHeading->setText(config.value(QStringLiteral("headings/categories"),
            QStringLiteral("Categories")).toString());
        form->addRow(QStringLiteral("Categories heading:"), categoriesHeading);
        root->addWidget(general);

        auto *menuGroup = new QGroupBox(QStringLiteral("Menu file"), dialog);
        auto *menuLayout = new QHBoxLayout(menuGroup);
        menuLayout->addWidget(new QLabel(QStringLiteral("Menu file:")));
        auto *menuPath = new QLineEdit;
        menuPath->setText(config.value(QStringLiteral("menu/file"),
            QStringLiteral("/etc/xdg/menus/lxqt-panel-applications.menu")).toString());
        menuLayout->addWidget(menuPath);
        auto *menuBrowse = new QToolButton;
        menuBrowse->setText(QStringLiteral("Browse…"));
        menuLayout->addWidget(menuBrowse);
        QObject::connect(menuBrowse, &QToolButton::clicked, dialog, [dialog, menuPath]() {
            const QString file = QFileDialog::getOpenFileName(dialog, QStringLiteral("Choose XDG menu file"),
                menuPath->text(), QStringLiteral("XDG menus (*.menu);;All files (*)"));
            if (!file.isEmpty()) menuPath->setText(file);
        });
        root->addWidget(menuGroup);
        root->addWidget(new QLabel(QStringLiteral("Custom menu file is saved but not applied yet.")));

        auto *shortcutGroup = new QGroupBox(QStringLiteral("Keyboard Shortcut"), dialog);
        auto *shortcutControls = new QVBoxLayout(shortcutGroup);
        const bool x11 = QGuiApplication::platformName() == QStringLiteral("xcb");
        auto *shortcutNote = new QLabel(shortcutGroup);
        shortcutNote->setWordWrap(true);
        if (x11) {
            shortcutNote->setText(QStringLiteral(
                "X11: Assign a shortcut to 'Show/hide LXQt Dashboard' in "
                "LXQt Configuration Center → Shortcut Keys. "
                "The Dashboard registers the action, but LXQt manages its key combination."));
        } else {
            shortcutNote->setText(QStringLiteral(
                "Wayland: Configure a global shortcut in your compositor's keyboard "
                "shortcut settings. For Wayfire, add a binding and command under "
                "[command] in the active Wayfire configuration file. "
                "For KWin, use its global shortcut settings."));
        }
        shortcutControls->addWidget(shortcutNote);
        auto *commandLabel = new QLabel(QStringLiteral(
            "Command for compositors supporting custom command shortcuts:"), shortcutGroup);
        commandLabel->setWordWrap(true);
        shortcutControls->addWidget(commandLabel);
        auto *commandRow = new QHBoxLayout;
        auto *command = new QLineEdit(QStringLiteral(
            "busctl --user call org.lxqt.Dashboard /org/lxqt/Dashboard org.lxqt.Dashboard Toggle"), shortcutGroup);
        command->setReadOnly(true);
        commandRow->addWidget(command, 1);
        auto *copyCommand = new QToolButton(shortcutGroup);
        copyCommand->setText(QStringLiteral("Copy command"));
        QObject::connect(copyCommand, &QToolButton::clicked, dialog, [command]() {
            QApplication::clipboard()->setText(command->text());
        });
        commandRow->addWidget(copyCommand);
        shortcutControls->addLayout(commandRow);
        root->addWidget(shortcutGroup);

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
        auto *reset = buttons->addButton(QStringLiteral("Reset"), QDialogButtonBox::ResetRole);
        root->addWidget(buttons);
        auto save = [=]() {
            QSettings out(QStringLiteral("LXQt"), QStringLiteral("DashboardWidget"));
            out.setValue(QStringLiteral("button/iconEnabled"), iconEnabled->isChecked());
            out.setValue(QStringLiteral("button/iconPath"), iconPath->text());
            out.setValue(QStringLiteral("button/textEnabled"), textEnabled->isChecked());
            out.setValue(QStringLiteral("button/text"), buttonText->text());
            out.setValue(QStringLiteral("button/fontEnabled"), fontEnabled->isChecked());
            out.setValue(QStringLiteral("button/fontSize"), fontSize->value());
            out.setValue(QStringLiteral("hover/enabled"), hoverEnabled->isChecked());
            out.setValue(QStringLiteral("hover/delay"), hoverDelay->value());
            out.setValue(QStringLiteral("category/delayEnabled"), delayEnabled->isChecked());
            out.setValue(QStringLiteral("category/delay"), delay->value());
            out.setValue(QStringLiteral("menu/file"), menuPath->text());
            out.setValue(QStringLiteral("headings/favourites"), favouritesHeading->text());
            out.setValue(QStringLiteral("headings/categories"), categoriesHeading->text());
            out.sync();
            applyButtonSettings();
            window_->reloadSectionHeadings();
            dashboardManager()->updateShortcutRegistration();
        };
        // Save edits when Close is pressed, like LXQt's panel settings dialog.
        QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, [=]() { save(); dialog->close(); });
        QObject::connect(reset, &QPushButton::clicked, dialog, [=]() {
            iconEnabled->setChecked(false);
            iconPath->clear();
            textEnabled->setChecked(true);
            buttonText->setText(QStringLiteral("Dashboard"));
            fontEnabled->setChecked(false);
            fontSize->setValue(11);
            hoverEnabled->setChecked(false);
            hoverDelay->setValue(250);
            delayEnabled->setChecked(false);
            delay->setValue(150);
            menuPath->setText(QStringLiteral("/etc/xdg/menus/lxqt-panel-applications.menu"));
            favouritesHeading->setText(QStringLiteral("Favourites"));
            categoriesHeading->setText(QStringLiteral("Categories"));
            save();
        });
        return dialog;
    }
private:
    void applyButtonSettings() {
        QSettings config(QStringLiteral("LXQt"), QStringLiteral("DashboardWidget"));
        const bool iconEnabled = config.value(QStringLiteral("button/iconEnabled"), false).toBool();
        const bool textEnabled = config.value(QStringLiteral("button/textEnabled"), true).toBool();
        const QString iconPath = config.value(QStringLiteral("button/iconPath"), QString()).toString();
        button_->setLauncherIcon(iconPath, iconEnabled);
        button_->setText(textEnabled ? config.value(QStringLiteral("button/text"), QStringLiteral("Dashboard")).toString() : QString());
        QFont font = QApplication::font(button_);
        if (config.value(QStringLiteral("button/fontEnabled"), false).toBool())
            font.setPointSize(config.value(QStringLiteral("button/fontSize"), 11).toInt());
        button_->setFont(font);
        // Prevent an invisible panel control when both icon and text are disabled.
        if (button_->text().isEmpty() && button_->icon().isNull()) button_->setText(QStringLiteral("Dashboard"));
        button_->refreshLauncherGeometry();
        button_->setHoverActivation(
            config.value(QStringLiteral("hover/enabled"), false).toBool(),
            config.value(QStringLiteral("hover/delay"), 250).toInt());
    }
    void toggle() { dashboardManager()->requestToggle(); }
    DashboardLauncherButton *button_;
    DashboardWindow *window_;
};

class DashboardPluginLibrary final : public QObject, public ILXQtPanelPluginLibrary {
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "lxqt.org/Panel/PluginInterface/3.0")
    Q_INTERFACES(ILXQtPanelPluginLibrary)
public:
    ILXQtPanelPlugin *instance(const ILXQtPanelPluginStartupInfo &info) const override {
        return new DashboardPlugin(info);
    }
};
#include "dashboard.moc"
