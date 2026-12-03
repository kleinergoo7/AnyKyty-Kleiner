#include "window.hpp"

#include "components.hpp"
#include "core.hpp"
#include "dialogs.hpp"
#include "follow.hpp"
#include "ipc.hpp"
#include "jobs.hpp"
#include "precook.hpp"
#include "steps_view.hpp"
#include "window_chrome.hpp"

#include <QAction>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QHeaderView>
#include <QIcon>
#include <QImageReader>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPixmapCache>
#include <QPlainTextEdit>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QStackedWidget>
#include <QStatusBar>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <stdexcept>
#include <utility>

namespace launcher {
namespace {

constexpr int identityRole = Qt::UserRole;
constexpr int artRole = Qt::UserRole + 1;
constexpr int readyRole = Qt::UserRole + 2;
constexpr auto versionCheckSetting = "check_for_updates";

class LauncherMark : public QWidget
{
public:
    LauncherMark()
    {
        setFixedSize(28, 28);
        setAccessibleName("AnyPS5");
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        icon.paint(&painter, rect());
    }

private:
    const QIcon icon{":/anyps5-mark.png"};
};

QString sourceName(const Game& game)
{
    if (game.assetMode == "tar") return "Sparse Btrfs archive";
    if (game.assetMode == "zar") return "ZArchive";
    if (game.assetMode == "external") return "External App0";
    return "App0 folder";
}

QString artworkPath(const Game* game, bool banner)
{
    if (game) {
        if (QFileInfo(game->artwork).isFile())
            return game->artwork;
        QStringList roots;
        if (!game->app0.isEmpty())
            roots.append(game->app0);
        if (!game->directory.isEmpty())
            roots.append(QDir(game->directory).filePath("app0"));
        if (!game->source.isEmpty())
            roots.append(QFileInfo(game->source).absolutePath());
        const QStringList names = banner ? QStringList{"pic1.png", "pic0.png", "pic1.jpg"} :
                                           QStringList{"pic1.png", "pic0.png", "icon0.png"};
        for (const auto& root : roots) {
            for (const auto& name : names) {
                const auto path = QDir(root).filePath("sce_sys/" + name);
                if (QFileInfo(path).isFile())
                    return path;
            }
        }
    }
    return banner ? QStringLiteral(":/artwork.png") : QString();
}

QPixmap artwork(const QString& path)
{
    if (path.isEmpty())
        return {};
    const auto key = path + "|" + QString::number(QFileInfo(path).lastModified().toMSecsSinceEpoch());
    QPixmap result;
    if (QPixmapCache::find(key, &result))
        return result;
    QImageReader reader(path);
    reader.setAutoTransform(true);
    if (const auto size = reader.size(); size.isValid() && size.width() > 1660)
        reader.setScaledSize(size.scaled(1660, 1000, Qt::KeepAspectRatio));
    result = QPixmap::fromImage(reader.read());
    if (!result.isNull())
        QPixmapCache::insert(key, result);
    return result;
}

void crop(QPainter& painter, const QRectF& rect, const QPixmap& image)
{
    if (image.isNull()) {
        painter.fillRect(rect, QColor("#23232A"));
        return;
    }
    const auto scale = std::max(rect.width() / image.width(), rect.height() / image.height());
    const auto width = rect.width() / scale;
    const auto height = rect.height() / scale;
    const QRectF source((image.width() - width) / 2, (image.height() - height) * .44, width, height);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawPixmap(rect, image, source);
}

class Banner : public QWidget
{
public:
    explicit Banner(bool dimmed = false) : dimmed_(dimmed) { setMinimumHeight(232); }
    void setArt(const QString& path)
    {
        auto current = QWidget::property("artwork").toString();
        if (current != path) {
            setProperty("artwork", path);
            image_ = artwork(path);
            update();
        }
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const auto edges = QRectF(rect()).adjusted(.5, .5, -.5, -.5);
        QPainterPath shape;
        shape.addRoundedRect(edges, 12, 12);
        painter.setClipPath(shape);
        crop(painter, edges, image_);
        if (dimmed_)
            painter.fillRect(edges, QColor(12, 12, 16, 100));
        painter.setClipping(false);
        painter.setPen(QColor(255, 255, 255, 20));
        painter.drawPath(shape);
    }

private:
    bool dimmed_;
    QPixmap image_;
};

class Shelf;

class Tile : public QStyledItemDelegate
{
public:
    explicit Tile(QListWidget* parent) : QStyledItemDelegate(parent), shelf_(parent) {}
    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override
    {
        return shelf_->gridSize() - QSize(12, 12);
    }
    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const auto name = index.data().toString();
        const bool ready = index.data(readyRole).toBool();
        const auto image = artwork(index.data(artRole).toString());
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        const auto rect = QRectF(option.rect).adjusted(.5, .5, -.5, -.5);
        const bool highlighted = option.state & (QStyle::State_Selected | QStyle::State_MouseOver);
        painter->setPen(highlighted ? QColor(255, 255, 255, 48) : QColor(255, 255, 255, 18));
        painter->setBrush(QColor(highlighted ? "#2B2B34" : "#23232A"));
        painter->drawRoundedRect(rect, 12, 12);
        const auto area = rect.adjusted(6, 6, -6, -54);
        QPainterPath clipping;
        clipping.addRoundedRect(area, 8, 8);
        painter->setClipPath(clipping);
        if (!image.isNull())
            crop(*painter, area, image);
        else
            placeholder(*painter, area, name, option.font);
        painter->setClipping(false);
        auto title = option.font;
        title.setPixelSize(15);
        title.setWeight(QFont::DemiBold);
        painter->setFont(title);
        painter->setPen(QColor("#F4F4F6"));
        const auto shortName = QFontMetrics(title).elidedText(name, Qt::ElideRight, qRound(rect.width() - 24));
        painter->drawText(QRectF(rect.x() + 12, rect.bottom() - 47, rect.width() - 24, 21),
                          Qt::AlignVCenter, shortName);
        auto footer = option.font;
        footer.setPixelSize(12);
        painter->setFont(footer);
        painter->setPen(QColor(ready ? "#34D399" : "#FBBF24"));
        painter->drawText(QRectF(rect.x() + 12, rect.bottom() - 24, rect.width() - 24, 16),
                          Qt::AlignVCenter, ready ? "Ready to play" : "Setup needed");
        painter->restore();
    }

private:
    static void placeholder(QPainter& painter, const QRectF& area, const QString& name, QFont title)
    {
        constexpr std::array<std::array<const char*, 2>, 4> colors{{
            {"#2A2A34", "#818CF8"}, {"#2A2A34", "#A0A0AE"}, {"#23232A", "#F4F4F6"}, {"#23232A", "#818CF8"}
        }};
        unsigned value = 0;
        for (const QChar character : name.toCaseFolded())
            value = value * 31 + character.unicode();
        const auto& scheme = colors[value % colors.size()];
        painter.fillRect(area, QColor(scheme[0]));
        auto ink = QColor(scheme[1]);
        ink.setAlpha(70);
        painter.setPen(ink);
        for (int line = 0; line < 7; ++line) {
            const auto x = area.right() - line * 11 + 10;
            painter.drawLine(QPointF(x, area.top()), QPointF(x - 73, area.bottom()));
        }
        const auto words = name.split(' ', Qt::SkipEmptyParts);
        const auto initial = words.size() > 1 ? words[0].left(1) + words[1].left(1) : name.left(2);
        title.setPixelSize(36);
        title.setWeight(QFont::DemiBold);
        painter.setFont(title);
        painter.setPen(QColor(scheme[1]));
        painter.drawText(area.adjusted(16, 0, -12, 0), Qt::AlignVCenter, initial.toUpper());
    }

    QListWidget* shelf_;
};

class Shelf : public QListWidget
{
public:
    Shelf()
    {
        setObjectName("tiles");
        setViewMode(QListView::IconMode);
        setMovement(QListView::Static);
        setResizeMode(QListView::Adjust);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setGridSize({220, 170});
        setMouseTracking(true);
        setUniformItemSizes(true);
        setItemDelegate(new Tile(this));
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QListWidget::resizeEvent(event);
        const auto width = maximumViewportSize().width() - verticalScrollBar()->sizeHint().width() - 7;
        const auto columns = std::max(1, width / 205);
        const auto cell = std::max(150, width / columns);
        const QSize size(cell, qRound((cell - 25) * .55) + 60);
        if (gridSize() != size)
            setGridSize(size);
    }
};

void openLocal(const QString& path)
{
    if (!path.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

struct Page
{
    QWidget* widget;
    QVBoxLayout* body;
    QHBoxLayout* heading;
};

} // namespace

struct Window::Impl
{
    Window& owner;
    Library library;
    Jobs jobs;
    Bridge bridge;
    QSettings prefs;
    std::optional<Snapshot> upstreamState;
    std::unique_ptr<Precook> precook;
    std::unique_ptr<Follower> follower;
    QString precookGame;
    QPointer<QProcess> archiveProcess;
    QString archiveGame;
    QString archivePath;
    QString archiveError;
    bool archiveStopping = false;
    bool shelfVisible;
    QStringList pending;

    QStackedWidget* pages;
    QWidget* libraryPage;
    QWidget* shadersPage;
    QStackedWidget* libraryStack;
    QPushButton* allGames;
    QPushButton* addGame;
    QPushButton* runtimeSetup;
    QLineEdit* search;
    QLabel* gameCount;
    QListWidget* gameList;
    Shelf* shelf;
    Banner* emptyLibrary;
    QLabel* emptySearch;
    QPushButton* addFirst;
    Banner* banner;
    Elided* title;
    Elided* identifiers;
    QWidget* playGroup;
    QPushButton* play;
    QPushButton* playMenu;
    QPushButton* prepare;
    QPushButton* closeGame;
    QPushButton* manage;
    QAction* edit;
    QAction* remove;
    QAction* refresh;
    QAction* audit;
    QLabel* gameStatus;
    QLabel* folder;
    QLabel* source;
    QPushButton* openGame;
    QPushButton* openCache;
    QLabel* cache;
    QLabel* recent;
    QPushButton* recentLog;
    StepsView* stepsView;
    QPushButton* cookOptions;
    QAction* cpuOnly;
    QAction* cookAgain;
    QAction* openStore;
    QString shaderStore;
    QPushButton* showDetails;
    QPushButton* cookAction;
    ShaderAction cookKind = ShaderAction::Prepare;
    double cookFloor = 0;
    QString cookFloorStem;
    QString cookFloorGame;
    QDialog* sourceDialog;
    QPushButton* clone;
    QPushButton* fetch;
    QPushButton* update;
    QPushButton* build;
    QLabel* checkout;
    QLabel* revision;
    QTableWidget* commits;
    QDialog* logDialog;
    Elided* logStatus;
    QPlainTextEdit* log;
    QPushButton* showLog;
    QPushButton* openLog;
    QPushButton* force;
    QString cookHint;
    QString jobMessage;
    std::unique_ptr<WindowChrome> chrome;

    explicit Impl(Window& window, const QString& directory)
        : owner(window), library(directory), jobs(directory, &window),
          bridge(directory, [this](const QJsonObject& request) { return dispatch(request); }, &window),
          prefs(QDir(directory).filePath("window.ini"), QSettings::IniFormat),
          shelfVisible(prefs.value("library_overview", library.selected.isEmpty()).toBool())
    {
        follower = std::make_unique<Follower>(&owner);
        follower->changed = [this] {
            if (!(precook && precook->running()))
                dropRunner();
            controls();
        };
        owner.setWindowTitle("Launcher");
        owner.setMinimumSize(900, 640);
        owner.resize(1190, 820);
        owner.restoreGeometry(prefs.value("window_geometry").toByteArray());
        makeShell();
        makeLibrary();
        makeShaders();
        makeRuntimeSource();
        makeJobLog();
        jobs.changed = [this] { jobChanged(); };
        jobs.line = [this](const QString& line) {
            pending.append(line);
            if (pending.size() > 1500)
                pending.removeFirst();
        };
        auto* pulse = new QTimer(&owner);
        QObject::connect(pulse, &QTimer::timeout, &owner, [this] { renderProgress(); });
        pulse->start(950);
        auto* logPulse = new QTimer(&owner);
        QObject::connect(logPulse, &QTimer::timeout, &owner, [this] {
            if (!pending.isEmpty()) {
                log->appendPlainText(pending.join('\n'));
                pending.clear();
            }
        });
        logPulse->start(100);
        jobMessage = bridge.listening() ? "Ready" : "Local agent unavailable";
        owner.statusBar()->showMessage(jobMessage);
        rebuildGames(library.selected);
        renderUpstream();
        if (library.games.isEmpty() && library.runtime.buildDir.isEmpty() && library.runtime.checkout.isEmpty())
            QTimer::singleShot(0, &owner, [this] { safe([this] { firstRun(); }); });
    }

    void firstRun()
    {
        auto setup = firstRunDialog(&owner);
        if (!setup)
            return;
        library.runtime = setup->runtime;
        library.games.append(setup->game);
        library.save();
        dropRunner();
        shelfVisible = false;
        rebuildGames(setup->game.id);
        renderUpstream();
    }

    const RunStatus* outside() const
    {
        return follower && !(precook && precook->running()) ? follower->active() : nullptr;
    }

    bool busy() const { return jobs.busy() || archiveProcess || (precook && precook->running()) || outside(); }
    Game* game() { return library.find(library.selected); }

    void safe(const std::function<void()>& action)
    {
        try {
            action();
        } catch (const std::exception& error) {
            QMessageBox::warning(&owner, "AnyKyty Launcher", QString::fromUtf8(error.what()));
        }
    }

    void requireIdle() const
    {
        if (const auto* run = outside())
            throw std::runtime_error(QString("A shader preparation is running outside the launcher (%1, pid %2). Pause it before starting another job.")
                                         .arg(run->stem).arg(run->pid).toStdString());
        if (busy())
            throw std::runtime_error("Wait for the current job to finish.");
    }

    Game selection()
    {
        if (auto* selected = game())
            return *selected;
        throw std::runtime_error("Choose a game from the library.");
    }

    QPushButton* action(const QString& label, std::function<void()> callback, const QString& role = {})
    {
        auto* control = button(label, role);
        QObject::connect(control, &QPushButton::clicked, &owner, [this, callback = std::move(callback)] { safe(callback); });
        return control;
    }

    QAction* item(QMenu* menu, const QString& label, std::function<void()> callback)
    {
        auto* entry = menu->addAction(label);
        QObject::connect(entry, &QAction::triggered, &owner, [this, callback = std::move(callback)] { safe(callback); });
        return entry;
    }

    void makeShell()
    {
        constexpr int railWidth = 216;
        constexpr int railInset = 12;
        constexpr int contentGutter = 24;
        auto* root = new QWidget;
        root->setObjectName("shell");
        root->setFocusPolicy(Qt::ClickFocus);
        owner.setCentralWidget(root);
        auto* shell = new QVBoxLayout(root);
        shell->setContentsMargins(0, 0, 0, 0);
        shell->setSpacing(0);
        auto* top = new QFrame;
        top->setObjectName("top");
        top->setFixedHeight(48);
        auto* topRow = new QHBoxLayout(top);
        topRow->setContentsMargins(0, 0, 12, 0);
        topRow->setSpacing(0);
        auto* identity = new QFrame;
        identity->setObjectName("topIdentity");
        identity->setFixedWidth(railWidth);
        auto* identityRow = new QHBoxLayout(identity);
        identityRow->setContentsMargins(railInset, 0, railInset, 0);
        identityRow->setSpacing(6);
        auto* leftControls = new QHBoxLayout;
        leftControls->setContentsMargins(0, 0, 0, 0);
        leftControls->setSpacing(6);
        identityRow->addLayout(leftControls);
        identityRow->addWidget(new LauncherMark, 0, Qt::AlignVCenter);
        auto* launcherName = new Elided("sectionTitle");
        launcherName->setFull("AnyKyty Launcher");
        identityRow->addWidget(launcherName, 1, Qt::AlignVCenter);
        topRow->addWidget(identity);
        topRow->addStretch();
        auto* rightControls = new QHBoxLayout;
        rightControls->setContentsMargins(0, 0, 0, 0);
        rightControls->setSpacing(6);
        auto* github = action({}, [] {
            if (!QDesktopServices::openUrl(QUrl(upstream)))
                throw std::runtime_error("Could not open the upstream repository.");
        }, "repositoryLink");
        github->setIcon(QIcon(":/github-mark.png"));
        github->setIconSize(QSize(20, 20));
        github->setFixedSize(32, 32);
        github->setAccessibleName("Open AnyPS5 on GitHub");
        github->setToolTip("Open AnyPS5 on GitHub");
        github->setFocusPolicy(Qt::TabFocus);
        rightControls->addWidget(github, 0, Qt::AlignVCenter);
        topRow->addLayout(rightControls);
        shell->addWidget(top);

        auto* main = new QHBoxLayout;
        main->setContentsMargins(0, 0, 0, 0);
        main->setSpacing(contentGutter);
        shell->addLayout(main, 1);
        auto* rail = new QFrame;
        rail->setObjectName("rail");
        rail->setFixedWidth(railWidth);
        auto* side = new QVBoxLayout(rail);
        side->setContentsMargins(railInset, 18, railInset, 12);
        side->setSpacing(6);
        main->addWidget(rail);
        pages = new QStackedWidget;
        main->addWidget(pages, 1);

        allGames = action("All games", [this] { shelfVisible = true; showLibrary(); renderGame(); }, "railButton");
        allGames->setCheckable(true);
        side->addWidget(allGames);
        search = new QLineEdit;
        search->setPlaceholderText("Find a game");
        search->setClearButtonEnabled(true);
        side->addWidget(search);
        QObject::connect(search, &QLineEdit::textChanged, &owner, [this] {
            filterGames();
            if (!search->text().trimmed().isEmpty() && !shelfVisible) {
                shelfVisible = true;
                showLibrary();
                renderGame();
            }
        });
        auto* find = new QShortcut(QKeySequence::Find, &owner);
        QObject::connect(find, &QShortcut::activated, search, [this] { search->setFocus(); });
        side->addSpacing(6);
        gameCount = text({}, "caption");
        side->addWidget(gameCount);
        gameList = new QListWidget;
        gameList->setObjectName("games");
        gameList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        gameList->setTextElideMode(Qt::ElideRight);
        side->addWidget(gameList, 1);
        QObject::connect(gameList, &QListWidget::currentItemChanged, &owner, [this] { selected(); });
        const auto showGame = [this] {
            if (game()) {
                shelfVisible = false;
                showLibrary();
                renderGame();
            }
        };
        QObject::connect(gameList, &QListWidget::itemClicked, &owner, showGame);
        QObject::connect(gameList, &QListWidget::itemActivated, &owner, showGame);
        auto* railDivider = new QFrame;
        railDivider->setObjectName("railDivider");
        side->addSpacing(6);
        side->addWidget(railDivider);
        side->addSpacing(6);
        addGame = action("Add a game…", [this] { addOrEdit(false); });
        side->addWidget(addGame);
        runtimeSetup = button("Runtime", "runtimeSetup");
        auto* runtimeMenu = new QMenu(runtimeSetup);
        item(runtimeMenu, "Runtime setup…", [this] { configureRuntime(); });
        item(runtimeMenu, "Runtime source…", [this] { showRuntimeSource(); });
        runtimeSetup->setMenu(runtimeMenu);
        side->addWidget(runtimeSetup);
        side->addWidget(action("Launcher setup…", [this] { configureLauncher(); }, "launcherSetup"));
#ifdef Q_OS_LINUX
        chrome = std::make_unique<WindowChrome>(owner, *top, *leftControls, *rightControls);
#endif
        root->setFocus(Qt::OtherFocusReason);
    }

    Page page(const QString& title, bool scrolls)
    {
        auto* page = new QWidget;
        page->setObjectName("canvas");
        auto* content = new QVBoxLayout(page);
        content->setContentsMargins(0, 18, 24, 12);
        content->setSpacing(12);
        auto* headingBar = new QWidget;
        headingBar->setFixedHeight(36);
        auto* heading = new QHBoxLayout(headingBar);
        heading->setContentsMargins(0, 0, 0, 0);
        heading->setSpacing(12);
        heading->addWidget(text(title, "heading"), 1, Qt::AlignVCenter);
        content->addWidget(headingBar);
        if (!scrolls) {
            pages->addWidget(page);
            return {page, content, heading};
        }
        auto* scroll = new QScrollArea;
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        scroll->setWidget(page);
        pages->addWidget(scroll);
        return {scroll, content, heading};
    }

    void makeLibrary()
    {
        const auto view = page("Library", true);
        libraryPage = view.widget;
        libraryStack = new QStackedWidget;
        view.body->addWidget(libraryStack, 1);
        auto* collection = new QWidget;
        auto* collectionBody = new QVBoxLayout(collection);
        collectionBody->setContentsMargins(0, 0, 0, 0);
        collectionBody->setSpacing(12);
        shelf = new Shelf;
        collectionBody->addWidget(shelf, 1);
        const auto activateTile = [this](QListWidgetItem* entry) {
            const auto id = entry->data(identityRole).toString();
            for (int i = 0; i < gameList->count(); ++i) {
                if (auto* row = gameList->item(i); row->data(identityRole).toString() == id) {
                    gameList->setCurrentItem(row);
                    shelfVisible = false;
                    renderGame();
                    break;
                }
            }
        };
        QObject::connect(shelf, &QListWidget::itemClicked, &owner, activateTile);
        QObject::connect(shelf, &QListWidget::itemActivated, &owner, activateTile);
        emptyLibrary = new Banner(true);
        emptyLibrary->setArt(":/artwork.png");
        auto* welcome = new QVBoxLayout(emptyLibrary);
        welcome->setContentsMargins(24, 18, 24, 24);
        welcome->setSpacing(12);
        welcome->addStretch();
        welcome->addWidget(text("Your library is empty", "heroTitle"));
        addFirst = action("Add a game…", [this] { addOrEdit(false); }, "primary");
        welcome->addWidget(addFirst, 0, Qt::AlignLeft);
        collectionBody->addWidget(emptyLibrary);
        emptySearch = text("No games match this search.", "muted");
        collectionBody->addWidget(emptySearch);
        collectionBody->addStretch();
        libraryStack->addWidget(collection);

        auto* detail = new QWidget;
        auto* content = new QVBoxLayout(detail);
        content->setContentsMargins(0, 0, 0, 0);
        content->setSpacing(12);
        banner = new Banner;
        banner->setMinimumHeight(154);
        banner->setMaximumHeight(248);
        content->addWidget(banner, 1);
        auto* captions = new QVBoxLayout;
        captions->setSpacing(4);
        title = new Elided("gameTitle");
        identifiers = new Elided("heroMeta");
        captions->addWidget(title);
        captions->addWidget(identifiers);
        content->addLayout(captions);

        auto* actions = new QHBoxLayout;
        actions->setSpacing(12);
        playGroup = new QWidget;
        auto* playSplit = new QHBoxLayout(playGroup);
        playSplit->setContentsMargins(0, 0, 0, 0);
        playSplit->setSpacing(0);
        play = action("Play", [this] { launch(selection()); }, "primarySplitMain");
        play->setMinimumWidth(104);
        playMenu = button(QString::fromUtf8("\u25BE"), "primarySplitMenu");
        playMenu->setAccessibleName("More play options");
        playMenu->setToolTip("More play options");
        auto* playOptions = new QMenu(playMenu);
        item(playOptions, "Play with live profiler", [this] { launch(selection(), true); });
        playMenu->setMenu(playOptions);
        playSplit->addWidget(play);
        playSplit->addWidget(playMenu);
        prepare = action("Prepare runtime", [this] { prepareGameRuntime(selection()); }, "primary");
        closeGame = action("Close game", [this] { jobs.closeGame(); }, "primary");
        auto* shadersLink = action("Shader preparation", [this] { showShaders(); });
        actions->addWidget(playGroup);
        for (auto* control : {prepare, closeGame, shadersLink})
            actions->addWidget(control);
        actions->addStretch();
        manage = button("Manage");
        auto* menu = new QMenu(manage);
        edit = item(menu, "Edit game…", [this] { addOrEdit(true); });
        refresh = item(menu, "Refresh libraries…", [this] { refreshGameLibraries(); });
        audit = item(menu, "Audit last game run", [this] { auditLast(); });
        menu->addSeparator();
        remove = item(menu, "Remove from library…", [this] { removeGame(); });
        manage->setMenu(menu);
        actions->addWidget(manage);
        content->addLayout(actions);
        gameStatus = text({}, "muted", true);
        content->addWidget(gameStatus);
        auto* row = new QHBoxLayout;
        row->setSpacing(12);
        const auto files = panel("Game files");
        folder = text({}, "muted", true);
        source = text({}, "muted", true);
        files.body->addWidget(folder);
        files.body->addWidget(source);
        files.body->addStretch();
        openGame = action("Open runtime folder", [this] { openLocal(selection().directory); });
        files.body->addWidget(openGame, 0, Qt::AlignLeft);
        row->addWidget(files.widget, 1);
        const auto data = panel("Shader cache");
        cache = text({}, "muted", true);
        data.body->addWidget(cache);
        data.body->addStretch();
        openCache = action("Open cache folder", [this] { openLocal(selection().cache()); });
        data.body->addWidget(openCache, 0, Qt::AlignLeft);
        row->addWidget(data.widget, 1);
        content->addLayout(row);
        auto* last = new QHBoxLayout;
        last->setSpacing(12);
        recent = text({}, "muted", true);
        recentLog = action("Open last game log", [this] { openLocal(lastRun(selection()).absoluteFilePath()); });
        last->addWidget(recent, 1);
        last->addWidget(recentLog);
        content->addLayout(last);
        content->addStretch();
        libraryStack->addWidget(detail);
    }

    void makeShaders()
    {
        const auto view = page("Shader preparation", false);
        shadersPage = view.widget;
        view.heading->setSpacing(8);
        auto* back = action("←", [this] { showLibrary(); }, "backToGame");
        back->setAccessibleName("Back to game");
        back->setToolTip("Back to game");
        back->setFixedWidth(34);
        view.heading->insertWidget(0, back);
        cookOptions = button("Options");
        auto* settings = new QMenu(cookOptions);
        openStore = item(settings, "Open store", [this] { openLocal(shaderStore); });
        settings->addSeparator();
        cpuOnly = settings->addAction("CPU steps only (1 to 4)");
        cpuOnly->setCheckable(true);
        cpuOnly->setToolTip("Builds the tool, collects the shaders and fills the store without using the GPU.");
        settings->addSeparator();
        cookAgain = item(settings, "Prepare shaders again", [this] { cook(selection(), 28800, cpuOnly->isChecked()); });
        settings->setToolTipsVisible(true);
        cookOptions->setMenu(settings);
        showDetails = button("Show details", "toggle");
        showDetails->setCheckable(true);
        showDetails->setChecked(prefs.value("shaders_advanced", false).toBool());
        cookAction = action("Prepare shaders", [this] { runShaderAction(); }, "primary");
        for (auto* control : {cookOptions, showDetails, cookAction})
            view.heading->addWidget(control);
        stepsView = new StepsView;
        view.body->addWidget(stepsView, 1);
        QObject::connect(showDetails, &QPushButton::toggled, &owner, [this](bool on) {
            prefs.setValue("shaders_advanced", on);
            applyDetails();
        });
        applyDetails();
    }

    void applyDetails()
    {
        const bool on = showDetails->isChecked();
        showDetails->setText(on ? "Hide details" : "Show details");
        cookOptions->setVisible(on);
        stepsView->setAdvanced(on);
    }

    void runShaderAction()
    {
        switch (cookKind) {
        case ShaderAction::Pause: {
            const auto entry = selection();
            if (precook && precook->running() && precookGame == entry.id) {
                precook->stop();
                renderProgress();
            } else if (const auto* run = followedRun(precookSetup(entry, library.runtime));
                       run && follower->kind(*run) == RunKind::Active) {
                pauseOutside(*run);
            }
            return;
        }
        case ShaderAction::Play:
            launch(selection());
            return;
        case ShaderAction::Prepare:
        case ShaderAction::Resume:
        case ShaderAction::Retry:
            cook(selection(), 28800, cpuOnly->isChecked());
            return;
        }
    }

    void renderAction(const ShaderSummary& summary, const Game& selected, bool cooking, const RunStatus* followed)
    {
        const bool idle = !busy();
        cookKind = summary.action;
        auto title = actionText(cookKind);
        QString tip;
        bool enabled = false;
        switch (cookKind) {
        case ShaderAction::Pause:
            if (cooking) {
                enabled = !precook->stopping();
            } else if (followed && follower->kind(*followed) == RunKind::Active) {
                enabled = followed->runner == "agent";
                if (!enabled)
                    tip = followed->runner == "launcher" ? "It was started in another launcher window: pause it there."
                                                         : "It was started outside the launcher: pause it where it was started.";
            } else {
                tip = "It has not answered for a while: stop it where it was started.";
            }
            if (summary.mode == ShaderMode::Stopping)
                title = "Pausing\u2026";
            break;
        case ShaderAction::Play:
            enabled = idle && QFileInfo(selected.binary()).isFile();
            if (!QFileInfo(selected.binary()).isFile())
                tip = "Prepare the runtime from this game's page first.";
            break;
        case ShaderAction::Prepare:
        case ShaderAction::Resume:
        case ShaderAction::Retry:
            enabled = idle && cookHint.isEmpty();
            tip = cookHint;
            break;
        }
        if (!enabled && !idle && tip.isEmpty() && cookKind != ShaderAction::Pause)
            tip = "Wait for the current job to finish.";
        cookAction->setText(title);
        cookAction->setEnabled(enabled);
        cookAction->setToolTip(tip);
    }

    void makeRuntimeSource()
    {
        sourceDialog = new QDialog(&owner);
        sourceDialog->setWindowTitle("Runtime source");
        sourceDialog->resize(760, 500);
        auto* body = new QVBoxLayout(sourceDialog);
        body->setContentsMargins(18, 18, 18, 18);
        body->setSpacing(12);
        auto* actions = new QHBoxLayout;
        actions->addStretch();
        body->addLayout(actions);
        clone = action("Clone AnyKyty…", [this] { cloneSource(); });
        fetch = action("Check upstream", [this] { checkUpstream(true, false); });
        update = action("Fast-forward", [this] { checkUpstream(true, true); }, "primary");
        for (auto* control : {clone, fetch, update})
            actions->addWidget(control);
        const auto runtime = panel("Runtime source");
        checkout = text({}, "muted", true);
        checkout->setTextInteractionFlags(Qt::TextSelectableByMouse);
        revision = text({}, "metricSmall", true);
        runtime.body->addWidget(checkout);
        runtime.body->addWidget(revision);
        auto* tools = new QHBoxLayout;
        build = action("Build runtime", [this] { buildSource(); });
        tools->addWidget(build);
        tools->addStretch();
        runtime.body->addLayout(tools);
        body->addWidget(runtime.widget);

        const auto history = panel("Recent commits");
        commits = new QTableWidget(0, 3);
        commits->setHorizontalHeaderLabels({"Revision", "Date", "Commit"});
        commits->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        commits->verticalHeader()->hide();
        commits->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
        commits->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
        commits->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        commits->setEditTriggers(QAbstractItemView::NoEditTriggers);
        commits->setSelectionBehavior(QAbstractItemView::SelectRows);
        commits->setShowGrid(false);
        commits->setMinimumHeight(280);
        commits->setWordWrap(false);
        QObject::connect(commits, &QTableWidget::cellDoubleClicked, &owner, [this](int row, int) {
            if (auto* revision = commits->item(row, 0))
                QDesktopServices::openUrl(QUrl(upstream + "/commit/" + revision->text()));
        });
        history.body->addWidget(commits, 1);
        body->addWidget(history.widget, 1);
    }

    void showRuntimeSource()
    {
        sourceDialog->show();
        sourceDialog->raise();
        sourceDialog->activateWindow();
        if (!busy() && !upstreamState && !library.runtime.checkout.isEmpty())
            checkUpstream(false, false);
    }

    void makeJobLog()
    {
        showLog = action("Job log", [this] { showJobLog(); }, "jobLogAction");
        owner.statusBar()->addPermanentWidget(showLog);
        showLog->hide();
        logDialog = new QDialog(&owner);
        logDialog->setWindowTitle("Job log");
        logDialog->resize(780, 460);
        auto* body = new QVBoxLayout(logDialog);
        body->setContentsMargins(18, 18, 18, 18);
        body->setSpacing(12);
        auto* actions = new QHBoxLayout;
        logStatus = new Elided("panelTitle");
        actions->addWidget(logStatus, 1);
        openLog = action("Open log", [this] { openLocal(jobs.logPath); });
        force = action("Force stop…", [this] {
            if (QMessageBox::question(&owner, "Force stop", "End the process immediately? Unsaved game or cache data may be lost.") ==
                QMessageBox::Yes)
                jobs.forceStop();
        });
        for (auto* control : {openLog, force})
            actions->addWidget(control);
        body->addLayout(actions);
        log = new QPlainTextEdit;
        log->setObjectName("log");
        log->setReadOnly(true);
        log->setMaximumBlockCount(1500);
        log->setLineWrapMode(QPlainTextEdit::WidgetWidth);
        log->setMinimumHeight(310);
        body->addWidget(log, 1);
    }

    void showJobLog()
    {
        logDialog->show();
        logDialog->raise();
        logDialog->activateWindow();
    }

    void showLibrary()
    {
        if (pages->currentWidget() == shadersPage && owner.statusBar()->currentMessage().isEmpty())
            owner.statusBar()->showMessage(jobMessage);
        pages->setCurrentWidget(libraryPage);
        allGames->setChecked(shelfVisible || !game());
    }

    void showShaders()
    {
        if (!game())
            return;
        if (owner.statusBar()->currentMessage() == jobMessage)
            owner.statusBar()->clearMessage();
        pages->setCurrentWidget(shadersPage);
        allGames->setChecked(false);
        renderProgress();
    }

    void filterGames()
    {
        shelf->clear();
        const auto hint = search->text().trimmed();
        for (int i = 0; i < library.games.size(); ++i) {
            const auto& entry = library.games[i];
            const bool match = (entry.name + ' ' + entry.titleId + ' ' + entry.version).contains(hint, Qt::CaseInsensitive);
            gameList->item(i)->setHidden(!match);
            if (match) {
                auto* tile = new QListWidgetItem(entry.name, shelf);
                tile->setData(identityRole, entry.id);
                tile->setData(artRole, artworkPath(&entry, false));
                tile->setData(readyRole, QFileInfo(entry.binary()).isFile());
                tile->setToolTip(entry.name);
            }
        }
        const auto count = library.games.size();
        gameCount->setText(QString("%1 %2").arg(count).arg(count == 1 ? "GAME" : "GAMES"));
        emptyLibrary->setVisible(!count);
        emptySearch->setVisible(count && !shelf->count());
        shelf->setVisible(shelf->count() > 0);
    }

    void rebuildGames(const QString& id)
    {
        const auto preferred = id;
        gameList->blockSignals(true);
        gameList->clear();
        for (const auto& entry : library.games) {
            auto* row = new QListWidgetItem(entry.name, gameList);
            row->setData(identityRole, entry.id);
            row->setToolTip(entry.name);
            if (entry.id == preferred)
                gameList->setCurrentItem(row);
        }
        if (gameList->count() && !gameList->currentItem())
            gameList->setCurrentRow(0);
        gameList->blockSignals(false);
        filterGames();
        selected();
    }

    void selected()
    {
        const auto* entry = gameList->currentItem();
        const auto id = entry ? entry->data(identityRole).toString() : QString();
        if (id != library.selected && pages->currentWidget() == shadersPage)
            showLibrary();
        library.selected = id;
        safe([this] { library.save(); });
        renderGame();
    }

    QFileInfo lastRun(const Game& entry) const
    {
        const auto logs = QDir(jobs.logsDirectory).entryInfoList(
            QStringList{"*-play-" + entry.id + "-*.log"}, QDir::Files, QDir::Time);
        return logs.isEmpty() ? QFileInfo() : logs.front();
    }

    void renderGame()
    {
        const auto* selected = game();
        const bool ready = selected && QFileInfo(selected->binary()).isFile();
        const bool showingShelf = shelfVisible || !selected;
        libraryStack->setCurrentIndex(showingShelf ? 0 : 1);
        allGames->setChecked(showingShelf && pages->currentWidget() == libraryPage);
        banner->setArt(artworkPath(selected, true));
        const bool playing = selected && jobs.busy() && jobs.kind == "play" && jobs.gameId == selected->id;
        playGroup->setVisible(ready && !playing);
        closeGame->setVisible(playing);
        prepare->setVisible(selected && !ready && (!selected->source.isEmpty() || selected->assetMode == "tar"));
        if (selected) {
            title->setFull(selected->name);
            QStringList meta;
            if (!selected->titleId.isEmpty()) meta.append(selected->titleId);
            if (!selected->version.isEmpty()) meta.append("Version " + selected->version);
            identifiers->setFull(meta.join("  ·  "));
            identifiers->setVisible(!meta.isEmpty());
            gameStatus->setText(playing ? "Running" : ready ? "Ready to play" : "Runtime needs preparation");
            folder->setText("Runtime  ·  " + QFileInfo(selected->directory).fileName());
            folder->setToolTip(QDir::toNativeSeparators(selected->directory));
            source->setText("Source  ·  " + sourceName(*selected));
            source->setToolTip(selected->archive.isEmpty() ? selected->app0 : selected->archive);
            const auto last = lastRun(*selected);
            recent->setText(last.exists() ? "Last session  ·  " + last.lastModified().toString("dd MMM yyyy, HH:mm") : QString());
            recent->setVisible(last.exists());
            recentLog->setVisible(last.exists());
            qsizetype files = 0;
            qint64 size = 0;
            for (const auto& count : cacheSummary(*selected)) { files += count.count; size += count.bytes; }
            cache->setText(files ? QString("%1 %2  ·  %3 MiB").arg(files).arg(files == 1 ? "file" : "files")
                            .arg(size / 1048576.0, 0, 'f', 1) : "No shader cache yet.");
            cookHint = shaderProblem(*selected);
        } else {
            cookHint.clear();
        }
        controls();
    }

    void controls()
    {
        const auto* selected = game();
        const bool idle = !busy();
        for (auto* control : {addGame, addFirst, runtimeSetup, clone})
            control->setEnabled(idle);
        for (auto* control : {manage, play, playMenu, prepare})
            control->setEnabled(selected && idle);
        refresh->setEnabled(selected && QFileInfo(selected->binary()).isFile() && idle);
        openGame->setEnabled(selected && QFileInfo(selected->directory).isDir());
        openCache->setEnabled(selected && QFileInfo(selected->cache()).isDir());
        const bool source = !library.runtime.checkout.isEmpty();
        fetch->setEnabled(source && idle);
        build->setEnabled(source && idle);
        update->setEnabled(source && idle && upstreamState && !upstreamState->dirty &&
                           upstreamState->branch == library.runtime.upstreamBranch);
        audit->setEnabled(selected && idle && lastRun(*selected).exists());
        openLog->setEnabled(!jobs.logPath.isEmpty());
        force->setEnabled(jobs.childRunning());
        renderProgress();
    }

    QString shaderProblem(const Game& entry) const
    {
        try {
            return precookProblem(precookSetup(entry, library.runtime));
        } catch (const std::exception& error) {
            return QString::fromUtf8(error.what());
        }
    }

    Precook* runnerFor(const Game* entry)
    {
        if (!entry)
            return nullptr;
        if (precook && (precookGame == entry->id || precook->running()))
            return precookGame == entry->id ? precook.get() : nullptr;
        try {
            precook = std::make_unique<Precook>(precookSetup(*entry, library.runtime));
            precookGame = entry->id;
        } catch (const std::exception&) {
            precook.reset();
            precookGame.clear();
        }
        return precook.get();
    }

    void dropRunner()
    {
        if (precook && !precook->running()) {
            precook.reset();
            precookGame.clear();
        }
    }

    const RunStatus* followedRun(const PrecookSetup& setup) const
    {
        const auto* run = follower->find(precook::stem(setup));
        if (!run)
            return nullptr;
        if (!run->game.isEmpty())
            return pathText(run->game) == pathText(setup.game) ? run : nullptr;
        return run->store.isEmpty() || pathText(run->store) == pathText(setup.store) ? run : nullptr;
    }

    QStringList factsOf(const RunStatus& run) const
    {
        QStringList facts{"Stem  " + run.stem, "Stamp  " + (run.stamp.isEmpty() ? QString("read in step 1") : run.stamp),
                          "Store  " + QDir::toNativeSeparators(run.store)};
        if (!run.game.isEmpty())
            facts.append("Game folder  " + QDir::toNativeSeparators(run.game));
        return facts;
    }

    static QString originOf(const RunStatus& run)
    {
        if (run.runner == "agent")
            return "Started from a terminal";
        if (run.runner == "launcher")
            return "Started from another launcher window";
        return "Started outside the launcher";
    }

    StepsPage shaderPage(const Game& shown, const Precook* runner, const RunStatus* followed, bool cooking)
    {
        StepsPage page;
        page.heading = shown.name;
        SummaryInput input;
        input.now = QDateTime::currentMSecsSinceEpoch();
        const auto kind = followed ? follower->kind(*followed) : RunKind::Ended;
        if (kind == RunKind::Active || kind == RunKind::Stalled) {
            page.origin = originOf(*followed);
            page.run = *followed;
            page.facts = factsOf(*followed);
            page.banner = kind == RunKind::Stalled
                ? QString("The precook with pid %1 has not reported for a while.").arg(followed->pid)
                : QString("Started outside the launcher (pid %1%2)").arg(followed->pid)
                     .arg(followed->runner == "agent" ? ", anykyty-agent" : QString());
            input.run = *followed;
            input.active = true;
            input.stalled = kind == RunKind::Stalled;
            return summarized(page, input);
        }
        page.problem = cooking ? QString() : cookHint;
        if (!runner)
            return summarized(page, input);
        page.run = runner->status();
        const bool anotherCopy = !cooking && precook && precook->running() && precook->stem() == page.run.stem;
        if (anotherCopy || (!cooking && !followed && follower->find(page.run.stem)))
            for (auto& step : page.run.steps)
                step.logFile.clear();
        page.facts = factsOf(page.run);
        page.facts.append("Effect bundle  " + (runner->setup().bundle.isEmpty() ? QString("none (graphics stages build in game)")
                                                                               : QDir::toNativeSeparators(runner->setup().bundle)));
        input.run = page.run;
        input.active = cooking;
        input.stopping = cooking && runner->stopping();
        if (kind == RunKind::Interrupted) {
            const auto step = followed->current >= 0 ? followed->current : std::max(0, followed->firstOpen());
            page.banner = QString("Interrupted at step %1 (pid %2 is gone). Resume continues it.").arg(step + 1).arg(followed->pid);
            if (!input.run.resume.valid())
                input.run.resume = followed->resume.valid() ? followed->resume : followed->progress;
        }
        return summarized(page, input);
    }

    StepsPage summarized(StepsPage page, SummaryInput input)
    {
        const bool sameRun = cookFloorStem == input.run.stem && cookFloorGame == input.run.game;
        if (input.active && sameRun)
            input.floor = cookFloor;
        page.summary = summarize(input);
        if (input.active) {
            cookFloor = page.summary.fraction;
            cookFloorStem = input.run.stem;
            cookFloorGame = input.run.game;
        } else if (sameRun) {
            cookFloor = 0;
            cookFloorStem.clear();
            cookFloorGame.clear();
        }
        return page;
    }

    void renderProgress()
    {
        const auto* selected = game();
        if (pages->currentWidget() != shadersPage || !selected)
            return;
        auto* runner = runnerFor(selected);
        std::optional<Precook> preview;
        if (!runner && precook && precook->running()) {
            try {
                runner = &preview.emplace(precookSetup(*selected, library.runtime));
            } catch (const std::exception&) {
            }
        }
        const bool cooking = runner && runner->running();
        const auto* followed = runner && !cooking ? followedRun(runner->setup()) : nullptr;
        const auto page = shaderPage(*selected, runner, followed, cooking);
        renderAction(page.summary, *selected, cooking, followed);
        shaderStore = page.run.store;
        openStore->setEnabled(QFileInfo(shaderStore).isDir());
        const bool idle = !busy();
        cpuOnly->setEnabled(idle);
        cookAgain->setEnabled(idle && cookHint.isEmpty());
        stepsView->display(page);
    }

    void renderUpstream()
    {
        commits->setRowCount(0);
        checkout->setText(library.runtime.checkout.isEmpty() ? "Select an existing AnyKyty checkout or clone upstream."
                                                            : QDir::toNativeSeparators(library.runtime.checkout));
        revision->setVisible(upstreamState.has_value());
        if (!upstreamState)
            return;
        const auto& info = *upstreamState;
        auto state = info.branch + "  ·  " + info.local.left(12) + (info.dirty ? "  ·  Local changes" : "  ·  Clean checkout");
        if (info.branch != library.runtime.upstreamBranch)
            state += "  ·  Tracking " + library.runtime.upstreamBranch;
        if (!info.remote.isEmpty())
            state += "  ·  Upstream " + info.remote.left(12);
        revision->setText(state);
        commits->setRowCount(static_cast<int>(info.commits.size()));
        for (int i = 0; i < commits->rowCount(); ++i) {
            const auto& row = info.commits[i];
            const std::array<QString, 3> cells{row.id, row.date, row.subject};
            for (int j = 0; j < static_cast<int>(cells.size()); ++j) {
                auto* field = new QTableWidgetItem(cells[j]);
                field->setToolTip(cells[j]);
                commits->setItem(i, j, field);
            }
        }
    }

    void clearLog()
    {
        pending.clear();
        log->clear();
    }

    void jobChanged()
    {
        QString message;
        if (jobs.busy())
            message = jobs.label;
        else if (archiveProcess)
            message = archiveStopping ? "Releasing App0" : "Opening the local game archive";
        else if (jobs.lastResult)
            message = jobs.label + "  ·  " + (jobs.lastResult->code ? QString("exit %1").arg(jobs.lastResult->code) : "finished");
        else
            message = "Ready";
        logStatus->setFull(message);
        showLog->setVisible(!jobs.logPath.isEmpty() || archiveProcess || !pending.isEmpty() || !log->document()->isEmpty());
        jobMessage = message;
        if (pages->currentWidget() != shadersPage)
            owner.statusBar()->showMessage(message);
        renderGame();
    }

    void addOrEdit(bool existing)
    {
        requireIdle();
        auto* selected = existing ? game() : nullptr;
        auto change = editGameDialog(&owner, selected, QDir(library.directory).filePath("games"));
        if (!change)
            return;
        if (selected)
            *selected = *change;
        else
            library.games.append(*change);
        dropRunner();
        shelfVisible = false;
        rebuildGames(change->id);
        showLibrary();
    }

    void removeGame()
    {
        requireIdle();
        const auto entry = selection();
        if (QMessageBox::question(&owner, "Remove game",
            QString("Remove %1 from the library? Its game files, logs, and saves stay on disk.").arg(entry.name)) != QMessageBox::Yes)
            return;
        library.games.removeIf([&](const Game& row) { return row.id == entry.id; });
        rebuildGames({});
    }

    void configureRuntime()
    {
        requireIdle();
        auto change = editRuntimeDialog(&owner, library.runtime);
        if (!change)
            return;
        if (change->checkout != library.runtime.checkout)
            upstreamState.reset();
        library.runtime = *change;
        library.save();
        dropRunner();
        renderUpstream();
        renderGame();
    }

    void configureLauncher()
    {
        const auto enabled = editLauncherDialog(&owner, library.directory, owner.versionCheckEnabled());
        if (!enabled.has_value())
            return;
        prefs.setValue(versionCheckSetting, *enabled);
        prefs.sync();
        if (prefs.status() != QSettings::NoError)
            throw std::runtime_error("Could not save launcher setup.");
    }

    void endArchive()
    {
        if (!archiveProcess)
            return;
        archiveStopping = true;
        archiveProcess->write("stop\n");
        archiveProcess->closeWriteChannel();
    }

    void withArchive(const Game& entry, std::function<void(QString)> ready)
    {
        if (entry.assetMode != "tar") {
            ready({});
            return;
        }
#ifndef Q_OS_WIN
        throw std::runtime_error("Sparse Btrfs archives open only on Windows. On Linux, extract the image from the archive, mount it "
                                 "(for example udisksctl loop-setup -r -f <image>, then udisksctl mount -b <device>), and choose "
                                 "Mounted external App0 folder in Edit game.");
#else
        const auto helper = QDir(QCoreApplication::applicationDirPath()).filePath("anykyty-agent.exe");
        if (!QFileInfo(helper).isFile())
            throw std::runtime_error("The native App0 provider is missing from this installation.");
        const auto mounts = QDir(library.directory).filePath("mounts");
        if (!QDir().mkpath(mounts))
            throw std::runtime_error("Could not create the local App0 mount directory.");
        archivePath = QDir(mounts).filePath(newId().left(12));
        archiveGame = entry.id;
        archiveError.clear();
        archiveStopping = false;
        clearLog();
        auto* provider = new QProcess(&owner);
        archiveProcess = provider;
        QStringList args{"archive", entry.archive, archivePath};
        if (!entry.archiveMember.isEmpty()) args << "--member" << entry.archiveMember;
        if (!entry.archiveContent.isEmpty()) args << "--content" << entry.archiveContent;
        const auto overlay = QDir(entry.directory).filePath("app0");
        if (QFileInfo(overlay).isDir()) args << "--overlay" << overlay;
        const auto failed = [this, provider](int code) {
            if (archiveProcess != provider)
                return;
            const auto extra = QString::fromUtf8(provider->readAllStandardError()).trimmed();
            if (!extra.isEmpty())
                archiveError = extra;
            const bool expected = archiveStopping && !code;
            archiveProcess = nullptr;
            archiveGame.clear();
            provider->deleteLater();
            if (!expected) {
                pending.append(archiveError.isEmpty() ? QString("Native App0 provider exited with code %1.").arg(code) : archiveError);
            }
            jobChanged();
            if (!expected) {
                logStatus->setFull("Archive projection failed");
                showJobLog();
            }
        };
        QObject::connect(provider, &QProcess::errorOccurred, &owner, [failed](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) failed(1);
        });
        QObject::connect(provider, &QProcess::finished, &owner, [failed](int code, QProcess::ExitStatus) { failed(code); });
        QObject::connect(provider, &QProcess::readyReadStandardError, &owner, [this, provider] {
            archiveError = QString::fromUtf8(provider->readAllStandardError()).trimmed();
            if (jobs.busy()) jobs.publish(archiveError);
            else pending.append(archiveError);
        });
        QObject::connect(provider, &QProcess::readyReadStandardOutput, &owner, [this, provider, ready, started = false]() mutable {
            while (provider->canReadLine()) {
                const auto line = QString::fromUtf8(provider->readLine()).trimmed();
                if (!started && line.startsWith("READY ")) {
                    started = true;
                    try {
                        ready(archivePath);
                    } catch (const std::exception& error) {
                        pending.append(QString::fromUtf8(error.what()));
                        showJobLog();
                        endArchive();
                    }
                } else if (!line.isEmpty()) {
                    pending.append(line);
                }
            }
        });
        provider->start(helper, args);
        jobChanged();
#endif
    }

    void startLiveProfiler(const Runtime& runtime, const QString& profileDir)
    {
        const auto plan = liveProfilerCommand(runtime, profileDir);
        if (!plan.error.isEmpty()) {
            owner.statusBar()->showMessage(plan.error);
            jobs.publish(plan.error);
            return;
        }
        QDir().mkpath(profileDir);
        auto* profiler = new QProcess;
        profiler->setWorkingDirectory(plan.command.directory);
        profiler->setProcessEnvironment(plan.command.environment);
        profiler->setStandardInputFile(QProcess::nullDevice());
        QPointer<QMainWindow> windowPtr(&owner);
        QPointer<Jobs> jobsPtr(&jobs);
        const auto reportError = [windowPtr, jobsPtr](const QString& message) {
            if (windowPtr && windowPtr->statusBar())
                windowPtr->statusBar()->showMessage(message);
            if (jobsPtr)
                jobsPtr->publish(message);
        };
        QObject::connect(profiler, &QProcess::errorOccurred, profiler, [profiler, reportError](QProcess::ProcessError error) {
            if (error == QProcess::FailedToStart) {
                reportError("Could not start live profiler: " + profiler->errorString());
                profiler->deleteLater();
            }
        });
        QObject::connect(profiler, &QProcess::finished, profiler, [profiler, reportError](int code, QProcess::ExitStatus status) {
            if (code != 0 || status == QProcess::CrashExit) {
                const auto errLines = QString::fromUtf8(profiler->readAllStandardError()).split('\n', Qt::SkipEmptyParts);
                const auto detail = errLines.isEmpty()
                    ? QString("Live profiler exited with code %1 (check that Python 3 with Tkinter is installed).").arg(code)
                    : errLines.first().trimmed();
                reportError(detail);
            }
            profiler->deleteLater();
        });
        profiler->start(plan.command.program, plan.command.arguments);
    }

    void launch(Game entry, bool liveProfiler = false)
    {
        requireIdle();
        if (!QFileInfo(entry.binary()).isFile())
            throw std::runtime_error("Prepare the game runtime before playing.");
        auto runtime = library.runtime;
        const auto profileDir = liveProfiler ? frameProfileDirectory(entry) : QString();
        withArchive(entry, [this, entry, runtime, liveProfiler, profileDir](const QString& mount) {
            auto command = launchCommand(entry, runtime, mount, profileDir);
            auto* runner = runnerFor(&entry);
            const bool precooked = runner && !runner->playStamp().isEmpty();
            const bool audit = precooked && runner->auditPending();
            if (precooked)
                command.environment = runner->playEnvironment(command.environment);
            clearLog();
            jobs.start("Playing " + entry.name, "play", entry.id, command, [this, entry, precooked](JobResult result) {
                endArchive();
                if (!precooked)
                    return;
                auto* runner = runnerFor(&entry);
                if (!runner || runner->running())
                    return;
                safe([this, runner, result] {
                    runner->changed = [this] { controls(); };
                    runner->finished = [this](bool) { jobChanged(); };
                    runner->checkSession(jobs.logPath, result.crashed || result.code != 0);
                });
            });
            if (precooked) {
                jobs.publish("Using the precooked shaders of stamp " + runner->playStamp() + " from " + QDir::toNativeSeparators(runner->setup().store) + ".");
                if (audit)
                    jobs.publish("Compile audit on for this session: step 9 checks it when the title exits.");
            }
            if (liveProfiler)
                startLiveProfiler(runtime, profileDir);
        });
    }

    void prepareGameRuntime(Game entry)
    {
        requireIdle();
        const auto runtime = library.runtime;
        withArchive(entry, [this, entry, runtime](const QString& mount) {
            clearLog();
            jobs.work("Preparing " + entry.name, "prepare", entry.id, [entry, runtime, mount](const Write& publish) {
                prepareGame(entry, runtime, publish, mount);
            }, [this, entry](JobResult result) {
                endArchive();
                if (result.code)
                    return;
                if (auto* updated = library.find(entry.id)) {
                    const auto data = readMetadata(QDir(updated->directory).filePath("app0"));
                    if (updated->titleId.isEmpty()) updated->titleId = data.titleId;
                    if (updated->version.isEmpty()) updated->version = data.version;
                    safe([this] { library.save(); });
                }
                filterGames();
                renderGame();
            });
        });
    }

    void refreshGameLibraries()
    {
        requireIdle();
        const auto entry = selection();
        if (QMessageBox::question(&owner, "Refresh runtime libraries",
            "Install the configured AnyKyty libraries for this game? The previous libraries are saved in a backup folder.") != QMessageBox::Yes)
            return;
        const auto runtime = library.runtime;
        clearLog();
        jobs.work("Refreshing libraries for " + entry.name, "libraries", entry.id,
                  [entry, runtime](const Write& publish) { refreshLibraries(entry, runtime, publish); });
    }

    void cook(Game entry, int seconds, bool cpuSteps)
    {
        requireIdle();
        auto setup = precookSetup(entry, library.runtime);
        setup.seconds = seconds;
        setup.cpuOnly = cpuSteps;
        precook = std::make_unique<Precook>(setup);
        precookGame = entry.id;
        precook->changed = [this] { controls(); };
        precook->finished = [this](bool ok) {
            owner.statusBar()->showMessage(ok ? "Shader preparation finished" : "Shader preparation paused");
            jobChanged();
        };
        precook->start();
        showShaders();
        jobChanged();
    }

    void pauseOutside(const RunStatus& run)
    {
        if (run.runner != "agent")
            throw std::runtime_error(QString("Pause it where it was started (pid %1).").arg(run.pid).toStdString());
        if (!stopRun(run))
            throw std::runtime_error(QString("Could not signal pid %1.").arg(run.pid).toStdString());
        owner.statusBar()->showMessage("Pausing: the shaders being compiled finish first, then Resume continues later.");
    }

    void stopCooking()
    {
        if (!precook || !precook->running()) {
            const auto* run = outside();
            if (!run)
                throw std::runtime_error("There is no shader preparation running.");
            pauseOutside(*run);
            return;
        }
        precook->stop();
        renderProgress();
    }

    void auditLast()
    {
        requireIdle();
        const auto entry = selection();
        const auto source = lastRun(entry);
        if (!source.exists())
            throw std::runtime_error("There is no captured run for this game.");
        clearLog();
        jobs.work("Auditing " + entry.name, "audit", entry.id, [source](const Write& publish) {
            publish(QString::fromUtf8(QJsonDocument(auditLog(source.absoluteFilePath())).toJson(QJsonDocument::Indented)).trimmed());
        });
        showJobLog();
    }

    void checkUpstream(bool remote, bool advance)
    {
        requireIdle();
        const auto runtime = library.runtime;
        auto next = std::make_shared<Snapshot>();
        clearLog();
        const auto label = advance ? "Updating " + runtime.upstreamBranch :
                           remote ? "Checking " + runtime.upstreamBranch : QStringLiteral("Reading checkout");
        jobs.work(label, "upstream", {},
                  [runtime, remote, advance, next](const Write& publish) { *next = inspectCheckout(runtime, remote, advance, publish); },
                  [this, next](JobResult result) {
            if (!result.code) { upstreamState = *next; renderUpstream(); controls(); }
        });
    }

    void cloneSource()
    {
        requireIdle();
        bool accepted = false;
        const auto sourceBranch = QInputDialog::getItem(&owner, "Clone AnyKyty", "Branch",
            {branch, "arch/30fps", "exp/shader-model"}, 0, true, &accepted).trimmed();
        if (!accepted)
            return;
        if (sourceBranch.isEmpty())
            throw std::runtime_error("Choose or enter a branch name.");
        const auto destination = QFileDialog::getSaveFileName(&owner, "Name the new " + sourceBranch + " checkout");
        if (destination.isEmpty())
            return;
        clearLog();
        auto created = std::make_shared<QString>();
        jobs.work("Cloning " + sourceBranch, "clone", {}, [destination, sourceBranch, created](const Write& publish) {
            *created = cloneCheckout(destination, publish, sourceBranch);
        }, [this, sourceBranch, created](JobResult result) {
            if (result.code)
                return;
            library.runtime.checkout = *created;
            library.runtime.upstreamBranch = sourceBranch;
            library.runtime.buildDir.clear();
            upstreamState.reset();
            safe([this] { library.save(); checkUpstream(false, false); });
        });
    }

    void buildSource()
    {
        requireIdle();
        clearLog();
        const auto runtime = library.runtime;
        jobs.work("Building " + runtime.upstreamBranch, "build", {},
                  [runtime](const Write& publish) { buildRuntime(runtime, publish); });
    }

    QJsonObject dispatch(const QJsonObject& order)
    {
        const auto request = order.value("action").toString();
        const auto answer = [](QJsonValue value) { return QJsonObject{{"result", std::move(value)}}; };
        const auto status = [this] {
            auto state = jobs.status();
            state.insert("busy", busy());
            state.insert("archive_active", archiveProcess != nullptr);
            if (archiveProcess && !jobs.busy()) {
                state.insert("job", archiveStopping ? "unmount" : "mount");
                state.insert("game_id", archiveGame);
                state.insert("name", archiveStopping ? "Releasing App0" : "Opening the local game archive");
                if (!archiveStopping) {
                    state.insert("exit_code", QJsonValue::Null);
                    state.insert("crashed", false);
                    state.insert("log", QJsonValue::Null);
                }
            }
            return state;
        };
        if (request == "status")
            return answer(status());
        if (request == "games") {
            QJsonArray rows;
            for (const auto& entry : library.games) {
                rows.append(QJsonObject{{"id", entry.id}, {"name", entry.name}, {"title_id", entry.titleId},
                    {"content_version", entry.version}, {"ready", QFileInfo(entry.binary()).isFile()}});
            }
            return answer(rows);
        }
        if (request == "recent-log")
            return answer(QJsonArray::fromStringList(jobs.tail.mid(std::max<qsizetype>(0, jobs.tail.size() - 80))));
        if (request == "close-game") {
            jobs.closeGame();
            return answer(status());
        }
        if (request == "stop-cook") {
            stopCooking();
            return answer(status());
        }
        if (request != "prepare" && request != "launch")
            throw std::runtime_error("Unknown launcher action.");
        const auto* entry = library.find(order.value("game_id").toString());
        if (!entry)
            throw std::runtime_error("Unknown game ID.");
        if (request == "prepare")
            prepareGameRuntime(*entry);
        else if (request == "launch")
            launch(*entry);
        return answer(status());
    }
};

Window::Window(const QString& directory) : impl_(std::make_unique<Impl>(*this, directory)) {}
Window::~Window() = default;

bool Window::versionCheckEnabled() const
{
    return impl_->prefs.value(versionCheckSetting, false).toBool();
}

void Window::closeEvent(QCloseEvent* event)
{
    if (impl_->jobs.busy() || (impl_->precook && impl_->precook->running())) {
        statusBar()->showMessage("Finish or stop the running job before closing the launcher.");
        event->ignore();
    } else if (impl_->archiveProcess) {
        impl_->endArchive();
        statusBar()->showMessage("Waiting for the local archive to unmount.");
        event->ignore();
    } else {
        impl_->prefs.setValue("library_overview", impl_->shelfVisible);
        impl_->prefs.setValue("window_geometry", saveGeometry());
        QMainWindow::closeEvent(event);
    }
}

void Window::paintEvent(QPaintEvent* event)
{
#ifdef Q_OS_LINUX
    if (impl_ && impl_->chrome) {
        QPainter painter(this);
        impl_->chrome->paintBackdrop(painter);
        return;
    }
#endif
    QMainWindow::paintEvent(event);
}

} // namespace launcher
