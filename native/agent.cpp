#include "core.hpp"
#include "ipc.hpp"
#include "precook.hpp"
#include "runstate.hpp"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QProcess>
#include <QSocketNotifier>

#include <cstdio>
#include <functional>

#ifdef Q_OS_UNIX
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
#include "archive_windows.hpp"

#include <windows.h>
#include <shellapi.h>

#include <string_view>
#endif

namespace {

using namespace launcher;

QString elapsed(qint64 ms)
{
    const auto seconds = ms / 1000;
    if (seconds >= 3600)
        return QString("%1 h %2 min").arg(seconds / 3600).arg(seconds % 3600 / 60, 2, 10, QChar('0'));
    if (seconds >= 60)
        return QString("%1 min %2 s").arg(seconds / 60).arg(seconds % 60, 2, 10, QChar('0'));
    return QString("%1 s").arg(seconds);
}

QString clock(qint64 ms)
{
    return ms > 0 ? QDateTime::fromMSecsSinceEpoch(ms).toString("yyyy-MM-dd HH:mm:ss") : QString("-");
}

void print(const QString& text)
{
    const auto bytes = text.toUtf8() + '\n';
    std::fwrite(bytes.constData(), 1, bytes.size(), stdout);
    std::fflush(stdout);
}

void complain(const QString& text)
{
    const auto bytes = text.toUtf8() + '\n';
    std::fwrite(bytes.constData(), 1, bytes.size(), stderr);
    std::fflush(stderr);
}

QString stepLine(const RunStep& step, int index)
{
    auto line = QString("[%1/9] %2: %3").arg(index + 1).arg(step.title, step.state);
    if (step.state != "pending" && step.state != "running")
        line += " (" + elapsed(step.elapsedMs) + ")";
    if (!step.detail.isEmpty())
        line += " · " + step.detail;
    return line;
}

void printSteps(const RunStatus& run, QMap<int, QString>& printed)
{
    for (int i = 0; i < run.steps.size(); ++i) {
        const auto& step = run.steps[i];
        const auto text = stepLine(step, i);
        if (step.state == "running") {
            if (!printed.contains(i) || !printed.value(i).contains(": running")) {
                print(text);
                printed.insert(i, text);
            }
            continue;
        }
        if (printed.value(i) != text && (step.state != "pending" || !step.detail.isEmpty() || printed.contains(i))) {
            print(text);
            printed.insert(i, text);
        }
    }
}

QString progressLine(const RunProgress& progress)
{
    if (!progress.valid())
        return {};
    auto text = QString("%1 / %2 %3 (%4 %)").arg(QLocale().toString(progress.done), QLocale().toString(progress.total),
                                                progress.unit).arg(int(100.0 * progress.done / progress.total));
    if (progress.etaSeconds >= 0)
        text += ", about " + elapsed(progress.etaSeconds * 1000) + " left";
    return text;
}

int summary(const RunStatus& run)
{
    print(QString("Total %1 · stem %2 · stamp %3 · store %4").arg(elapsed(run.totalMs()), run.stem,
          run.stamp.isEmpty() ? QString("-") : run.stamp, run.store));
    if (run.result == "finished") {
        print(run.message.isEmpty() ? QString("Finished.") : "Finished: " + run.message);
        return 0;
    }
    const auto open = run.firstOpen();
    const auto where = open >= 0 ? QString(" at step %1").arg(open + 1) : QString();
    if (run.result == "stopped") {
        print(QString("Stopped%1: %2").arg(where, run.message));
        print("Run the same command again to resume where it stopped.");
        return 3;
    }
    print(QString("Failed%1: %2").arg(where, run.message));
    return 1;
}

#ifdef Q_OS_UNIX
int stopPipe[2] = {-1, -1};

void onSignal(int)
{
    const char byte = 1;
    if (stopPipe[1] >= 0)
        (void)!::write(stopPipe[1], &byte, 1);
}

void watchSignals(QObject* parent, std::function<void()> stop)
{
    if (::pipe(stopPipe) != 0)
        return;
    for (const auto descriptor : stopPipe)
        ::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
    ::fcntl(stopPipe[0], F_SETFL, ::fcntl(stopPipe[0], F_GETFL) | O_NONBLOCK);
    auto* notifier = new QSocketNotifier(stopPipe[0], QSocketNotifier::Read, parent);
    QObject::connect(notifier, &QSocketNotifier::activated, parent, [stop = std::move(stop)] {
        char buffer[16];
        while (::read(stopPipe[0], buffer, sizeof(buffer)) > 0) {
        }
        stop();
    });
    struct sigaction action {};
    action.sa_handler = onSignal;
    sigemptyset(&action.sa_mask);
    for (const int number : {SIGTERM, SIGINT, SIGHUP})
        ::sigaction(number, &action, nullptr);
}
#else
void watchSignals(QObject*, std::function<void()>) {}
#endif

PrecookSetup cookSetup(const QCommandLineParser& parser, const QStringList& positions, const QString& directory)
{
    Game game;
    Runtime runtime;
    if (positions.size() == 2) {
        Library library(directory);
        const auto* entry = library.find(positions[1]);
        if (!entry)
            throw std::runtime_error("Unknown game ID. List them with: anykyty-agent games");
        game = *entry;
        runtime = library.runtime;
    }
    const auto set = [&](const char* name, QString& target) {
        if (parser.isSet(name))
            target = QDir::cleanPath(QFileInfo(parser.value(name)).absoluteFilePath());
    };
    set("build", runtime.buildDir);
    set("checkout", runtime.checkout);
    set("game", game.directory);
    set("app0", game.app0);
    set("store", game.precookStore);
    set("bundle", game.effectBundle);
    set("executable", game.executable);
    if (parser.isSet("title"))
        game.titleId = parser.value("title");
    if (parser.isSet("version"))
        game.version = parser.value("version");
    if (positions.size() != 2 && (runtime.buildDir.isEmpty() || game.directory.isEmpty()))
        throw std::runtime_error("Give a game ID from the launcher library, or --build (the AnyKyty build folder) and --game (the game folder).");
    if (game.executable.isEmpty() && parser.isSet("game"))
        game.executable = findGameExecutable(game.directory);
    auto setup = precookSetup(game, runtime);
    bool valid = false;
    const int seconds = parser.value("seconds").toInt(&valid);
    if (!valid || seconds < 60 || seconds > 604800)
        throw std::runtime_error("--seconds expects a number from 60 to 604800.");
    setup.seconds = seconds;
    setup.cpuOnly = parser.isSet("cpu-only");
    setup.runner = "agent";
    return setup;
}

int cook(const QCommandLineParser& parser, const QStringList& positions, const QString& directory, QCoreApplication& app)
{
    const auto setup = cookSetup(parser, positions, directory);
    if (parser.isSet("detach")) {
#ifdef Q_OS_UNIX
        QStringList arguments = app.arguments().mid(1);
        arguments.removeAll("--detach");
        arguments.append("--no-log");
        QProcess child;
        child.setProgram(app.applicationFilePath());
        child.setArguments(arguments);
        child.setStandardInputFile(QProcess::nullDevice());
        child.setStandardOutputFile(QProcess::nullDevice());
        child.setStandardErrorFile(QProcess::nullDevice());
        child.setChildProcessModifier([] { ::setsid(); });
        qint64 pid = 0;
        if (!child.startDetached(&pid))
            throw std::runtime_error("Could not start the background run.");
        print(QString("Started in the background (pid %1). Follow it from the game's Shader preparation view or with anykyty-agent status. Stop it with anykyty-agent stop.").arg(pid));
        return 0;
#else
        throw std::runtime_error("--detach is not available on this system.");
#endif
    }
    const bool showLog = !parser.isSet("no-log");
    Precook run(setup);
    QMap<int, QString> printed;
    int code = 1;
    run.line = [showLog](int, const QString& text) {
        if (showLog)
            print("      " + text);
    };
    run.changed = [&] { printSteps(run.status(), printed); };
    run.finished = [&](bool) {
        const auto status = run.status();
        printSteps(status, printed);
        code = summary(status);
        app.quit();
    };
    watchSignals(&app, [&] { run.stop(); });
    run.start();
    app.exec();
    return code;
}

void showRun(const RunStatus& run, RunKind kind)
{
    const auto now = QDateTime::currentMSecsSinceEpoch();
    print(QString("%1 · %2 · pid %3 (%4) · started %5 · updated %6 s ago")
              .arg(run.stem, kindText(run, kind)).arg(run.pid).arg(run.runner.isEmpty() ? QString("?") : run.runner, clock(run.startedAt))
              .arg(std::max<qint64>(0, (now - run.updatedAt) / 1000)));
    print(QString("  stamp %1 · store %2%3").arg(run.stamp.isEmpty() ? QString("-") : run.stamp, run.store,
                                                 run.cpuOnly ? QString(" · CPU steps only") : QString()));
    for (int i = 0; i < run.steps.size(); ++i)
        print("  " + stepLine(run.steps[i], i));
    if (const auto text = progressLine(run.progress); !text.isEmpty() && kind == RunKind::Active)
        print("  Progress " + text);
    if (!run.result.isEmpty())
        print(QString("  Result: %1 · %2 · %3").arg(run.result, run.message, clock(run.finishedAt)));
    print(QString("  Logs: %1").arg(logFolder(run.stem)));
}

int status(bool all)
{
    const auto runs = readStatuses();
    if (runs.isEmpty()) {
        print(QString("No precook has run yet. Records are kept in %1").arg(QDir::toNativeSeparators(stateRoot())));
        return 0;
    }
    int shown = 0;
    int hidden = 0;
    for (const auto& run : runs) {
        const auto kind = classify(run);
        const bool live = kind == RunKind::Active || kind == RunKind::Stalled;
        if (!live && !all && shown >= 3) {
            ++hidden;
            continue;
        }
        if (shown++)
            print("");
        showRun(run, kind);
    }
    if (hidden)
        print(QString("\n%1 older run(s) not shown: anykyty-agent status --all").arg(hidden));
    return 0;
}

int stop(const QString& stem, const QString& directory)
{
    QList<RunStatus> live;
    for (const auto& run : readStatuses()) {
        const auto kind = classify(run);
        if ((kind == RunKind::Active || kind == RunKind::Stalled) && (stem.isEmpty() || run.stem == stem))
            live.append(run);
    }
    if (live.isEmpty()) {
        complain(stem.isEmpty() ? "No precook is running." : QString("No precook of %1 is running.").arg(stem));
        return 1;
    }
    if (live.size() > 1) {
        QStringList names;
        for (const auto& run : live)
            names.append(run.stem);
        complain("Several precooks are running: " + names.join(", ") + ". Name one: anykyty-agent stop STEM");
        return 2;
    }
    const auto& run = live.first();
    if (run.runner == "agent") {
        if (!stopRun(run)) {
            complain(QString("Could not signal pid %1.").arg(run.pid));
            return 1;
        }
        print(QString("Sent SIGTERM to pid %1: %2 stops at a clean point. Run the same cook command again to resume.").arg(run.pid).arg(run.stem));
        return 0;
    }
    const auto result = callAgent(directory, {{"action", "stop-cook"}});
    if (!result.value("ok").toBool()) {
        complain(result.value("error").toString());
        return 1;
    }
    print(QString("Asked the launcher (pid %1) to stop %2.").arg(run.pid).arg(run.stem));
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
#ifdef Q_OS_WIN
    if (argc > 1 && std::string_view(argv[1]) == "archive") {
        int wideCount = 0;
        auto* arguments = CommandLineToArgvW(GetCommandLineW(), &wideCount);
        if (!arguments) {
            std::fputs("Could not read the archive command line.\n", stderr);
            return 2;
        }
        const auto result = launcher::runArchive(wideCount - 1, arguments + 1);
        LocalFree(arguments);
        return result;
    }
#endif
    QCoreApplication app(argc, argv);
    app.setApplicationName("Launcher");
    app.setOrganizationName("AnyKyty");
    QCommandLineParser parser;
    parser.setApplicationDescription(
        "Run and follow the AnyKyty shader precook, and talk to the local launcher.\n\n"
        "  cook [GAME_ID]  Run the nine steps. Without GAME_ID, give --build and --game.\n"
        "  status          Show the active and last precook runs.\n"
        "  stop [STEM]     Stop a running precook at a clean point.\n"
        "  games, prepare GAME_ID, launch GAME_ID, recent-log, close-game, launcher-status\n"
        "                  Ask the open launcher window.\n\n"
        "Exit codes of cook: 0 done, 1 failed, 2 wrong usage, 3 stopped (run it again to resume), 4 another run of the same title is active.");
    parser.addHelpOption();
    parser.addOption({"data-dir", "Launcher profile to read the library from (GAME_ID, launcher actions).", "path"});
    parser.addOption({"build", "AnyKyty build folder (the one with CMakeCache.txt).", "path"});
    parser.addOption({"checkout", "AnyKyty checkout. Default: found from the build folder.", "path"});
    parser.addOption({"game", "Game folder (holds the converted executable).", "path"});
    parser.addOption({"app0", "The title's data folder (App0). Default: app0 in the game folder.", "path"});
    parser.addOption({"executable", "Converted executable. Default: the largest one in the game folder.", "file"});
    parser.addOption({"store", "Precook store. Default: precook-store in the game folder.", "path"});
    parser.addOption({"bundle", "Effect bundle of the title, when it has one.", "file"});
    parser.addOption({"title", "Title ID. Default: read from the data folder.", "id"});
    parser.addOption({"version", "Content version. Default: read from the data folder.", "version"});
    parser.addOption({"seconds", "Longest GPU precook run (step 5), in seconds.", "seconds", "28800"});
    parser.addOption({"cpu-only", "Run steps 1 to 4 only: no GPU work."});
    parser.addOption({"detach", "Start in the background and return."});
    parser.addOption({"no-log", "Print the steps without the live log."});
    parser.addOption({"all", "status: show every recorded run."});
    parser.addPositionalArgument("action", "cook, status, stop, games, prepare, launch, recent-log, close-game, launcher-status");
    parser.addPositionalArgument("argument", "GAME_ID for cook, prepare and launch; STEM for stop.", "[argument]");
    parser.process(app);
    const auto positions = parser.positionalArguments();
    if (positions.isEmpty() || positions.size() > 2)
        parser.showHelp(2);
    auto action = positions[0];
    if (action == "stop-cook")
        action = "stop";
    if (action == "steps")
        action = "status";
    try {
        const auto directory = dataDirectory(parser.value("data-dir"));
        if (action == "cook")
            return cook(parser, positions, directory, app);
        if (action == "status")
            return status(parser.isSet("all"));
        if (action == "stop")
            return stop(positions.value(1), directory);
        QJsonObject request{{"action", action == "launcher-status" ? QString("status") : action}};
        if (action == "prepare" || action == "launch") {
            if (positions.size() != 2)
                parser.showHelp(2);
            request.insert("game_id", positions[1]);
        }
        const auto result = callAgent(directory, request);
        const auto output = QJsonDocument(result).toJson(QJsonDocument::Indented);
        std::fwrite(output.constData(), 1, output.size(), stdout);
        return result.value("ok").toBool() ? 0 : 1;
    } catch (const RunRefused& error) {
        complain(QString::fromUtf8(error.what()));
        return 4;
    } catch (const std::exception& error) {
        complain(QString::fromUtf8(error.what()));
        return 2;
    }
}
