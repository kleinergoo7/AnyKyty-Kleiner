#include "runstate.hpp"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>

#include <algorithm>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace launcher {
namespace {

using namespace Qt::StringLiterals;

QString fileName(const QString& stem)
{
    static const QRegularExpression unsafe(uR"([^A-Za-z0-9._-])"_s);
    auto name = stem;
    name.replace(unsafe, u"_"_s);
    return name.isEmpty() ? u"unnamed"_s : name;
}

QString root()
{
    return stateRoot();
}

} // namespace

QString stateRoot()
{
    QString base = qEnvironmentVariable("XDG_STATE_HOME");
#ifdef Q_OS_WIN
    if (base.isEmpty())
        base = qEnvironmentVariable("LOCALAPPDATA");
    if (base.isEmpty())
        base = QDir::homePath() + u"/AppData/Local"_s;
    return QDir::cleanPath(base + u"/AnyKyty/precook"_s);
#else
    if (base.isEmpty() || !QDir::isAbsolutePath(base))
        base = QDir::homePath() + u"/.local/state"_s;
    return QDir::cleanPath(base + u"/anykyty/precook"_s);
#endif
}

QString statusPath(const QString& stem)
{
    return root() + u'/' + fileName(stem) + u".json"_s;
}

QString logFolder(const QString& stem)
{
    return root() + u'/' + fileName(stem) + u".logs"_s;
}

QString logPath(const QString& stem, int index, const QString& id)
{
    return u"%1/%2-%3.log"_s.arg(logFolder(stem)).arg(index + 1).arg(id);
}

QString lockPath(const QString& stem)
{
    return root() + u'/' + fileName(stem) + u".lock"_s;
}

qint64 RunStatus::totalMs() const
{
    qint64 total = 0;
    for (const auto& step : steps)
        total += step.elapsedMs;
    return total;
}

int RunStatus::firstOpen() const
{
    for (int i = 0; i < steps.size(); ++i)
        if (steps[i].state != u"done"_s && steps[i].state != u"skipped"_s)
            return i;
    return -1;
}

QJsonObject RunStatus::toJson() const
{
    QJsonArray rows;
    for (int i = 0; i < steps.size(); ++i) {
        const auto& step = steps[i];
        rows.append(QJsonObject{{u"index"_s, i + 1}, {u"id"_s, step.id}, {u"title"_s, step.title}, {u"state"_s, step.state},
                                {u"detail"_s, step.detail}, {u"started_at"_s, step.startedAt}, {u"ended_at"_s, step.finishedAt},
                                {u"elapsed_ms"_s, step.elapsedMs}, {u"log"_s, step.logFile}});
    }
    QJsonObject progressRow{{u"done"_s, progress.done}, {u"total"_s, progress.total}, {u"unit"_s, progress.unit}};
    progressRow.insert(u"eta_seconds"_s, progress.etaSeconds >= 0 ? QJsonValue(progress.etaSeconds) : QJsonValue());
    const auto resumeRow = resume.valid() ? QJsonValue(QJsonObject{{u"done"_s, resume.done}, {u"total"_s, resume.total}}) : QJsonValue();
    QJsonObject outcome;
    if (!result.isEmpty())
        outcome = QJsonObject{{u"state"_s, result}, {u"message"_s, message}, {u"ended_at"_s, finishedAt}};
    return {{u"schema"_s, schema}, {u"stem"_s, stem}, {u"stamp"_s, stamp}, {u"store"_s, store}, {u"game"_s, game},
            {u"title"_s, title}, {u"version"_s, version}, {u"runner"_s, runner}, {u"pid"_s, pid},
            {u"started_at"_s, startedAt}, {u"updated_at"_s, updatedAt}, {u"cpu_only"_s, cpuOnly}, {u"current"_s, current + 1},
            {u"total_ms"_s, totalMs()}, {u"steps"_s, rows}, {u"progress"_s, progressRow}, {u"resume_progress"_s, resumeRow}, {u"result"_s, outcome}};
}

RunStatus RunStatus::fromJson(const QJsonObject& value)
{
    RunStatus status;
    status.schema = value.value(u"schema"_s).toInt();
    status.stem = value.value(u"stem"_s).toString();
    status.stamp = value.value(u"stamp"_s).toString();
    status.store = value.value(u"store"_s).toString();
    status.game = value.value(u"game"_s).toString();
    status.title = value.value(u"title"_s).toString();
    status.version = value.value(u"version"_s).toString();
    status.runner = value.value(u"runner"_s).toString();
    status.pid = value.value(u"pid"_s).toInteger();
    status.startedAt = value.value(u"started_at"_s).toInteger();
    status.updatedAt = value.value(u"updated_at"_s).toInteger();
    status.cpuOnly = value.value(u"cpu_only"_s).toBool();
    status.current = value.value(u"current"_s).toInt() - 1;
    for (const auto& entry : value.value(u"steps"_s).toArray()) {
        const auto row = entry.toObject();
        RunStep step;
        step.id = row.value(u"id"_s).toString();
        step.title = row.value(u"title"_s).toString();
        step.state = row.value(u"state"_s).toString(u"pending"_s);
        step.detail = row.value(u"detail"_s).toString();
        step.startedAt = row.value(u"started_at"_s).toInteger();
        step.finishedAt = row.value(u"ended_at"_s).toInteger();
        step.elapsedMs = row.value(u"elapsed_ms"_s).toInteger();
        step.logFile = row.value(u"log"_s).toString();
        status.steps.append(step);
    }
    const auto progress = value.value(u"progress"_s).toObject();
    status.progress.done = progress.value(u"done"_s).toInteger();
    status.progress.total = progress.value(u"total"_s).toInteger();
    status.progress.unit = progress.value(u"unit"_s).toString();
    status.progress.etaSeconds = progress.value(u"eta_seconds"_s).isNull() ? -1 : progress.value(u"eta_seconds"_s).toInteger(-1);
    const auto resume = value.value(u"resume_progress"_s).toObject();
    status.resume.done = resume.value(u"done"_s).toInteger();
    status.resume.total = resume.value(u"total"_s).toInteger();
    const auto outcome = value.value(u"result"_s).toObject();
    status.result = outcome.value(u"state"_s).toString();
    status.message = outcome.value(u"message"_s).toString();
    status.finishedAt = outcome.value(u"ended_at"_s).toInteger();
    return status;
}

bool writeStatus(const RunStatus& status)
{
    if (status.stem.isEmpty() || !QDir().mkpath(root()))
        return false;
    QSaveFile file(statusPath(status.stem));
    const auto data = QJsonDocument(status.toJson()).toJson(QJsonDocument::Compact);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit();
}

bool readStatus(const QString& path, RunStatus* status)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        return false;
    auto read = RunStatus::fromJson(document.object());
    if (read.schema != runSchema || read.stem.isEmpty())
        return false;
    read.file = path;
    *status = std::move(read);
    return true;
}

QList<RunStatus> readStatuses()
{
    QList<RunStatus> runs;
    const QDir folder(root());
    for (const auto& entry : folder.entryInfoList({u"*.json"_s}, QDir::Files, QDir::Name)) {
        RunStatus status;
        if (readStatus(entry.absoluteFilePath(), &status))
            runs.append(std::move(status));
    }
    std::sort(runs.begin(), runs.end(), [](const RunStatus& a, const RunStatus& b) { return a.updatedAt > b.updatedAt; });
    return runs;
}

bool processAlive(qint64 pid)
{
    if (pid <= 0)
        return false;
#ifdef Q_OS_UNIX
    if (::kill(pid_t(pid), 0) == 0)
        return true;
    return errno == EPERM;
#else
    return false;
#endif
}

RunKind classify(const RunStatus& status, qint64 now)
{
    if (!status.result.isEmpty())
        return RunKind::Ended;
    if (!processAlive(status.pid))
        return RunKind::Interrupted;
    if (now <= 0)
        now = QDateTime::currentMSecsSinceEpoch();
    return now - status.updatedAt > freshMs ? RunKind::Stalled : RunKind::Active;
}

QString kindText(const RunStatus& status, RunKind kind)
{
    switch (kind) {
    case RunKind::Active: return status.result.isEmpty() && status.current >= 0 ? u"running"_s : u"starting"_s;
    case RunKind::Stalled: return u"not responding"_s;
    case RunKind::Interrupted: {
        const auto open = status.current >= 0 ? status.current : status.firstOpen();
        return open >= 0 ? u"interrupted at step %1"_s.arg(open + 1) : u"interrupted"_s;
    }
    case RunKind::Ended: break;
    }
    return status.result;
}

bool stopRun(const RunStatus& status)
{
#ifdef Q_OS_UNIX
    return status.pid > 0 && ::kill(pid_t(status.pid), SIGTERM) == 0;
#else
    Q_UNUSED(status);
    return false;
#endif
}

struct RunLock::Impl
{
#ifdef Q_OS_UNIX
    int descriptor = -1;
#else
    std::unique_ptr<QLockFile> file;
#endif
};

RunLock::RunLock() : impl_(std::make_unique<Impl>()) {}
RunLock::~RunLock() { release(); }

bool RunLock::held() const
{
#ifdef Q_OS_UNIX
    return impl_->descriptor >= 0;
#else
    return impl_->file && impl_->file->isLocked();
#endif
}

bool RunLock::acquire(const QString& stem, QString* message)
{
    if (held())
        return true;
    if (!QDir().mkpath(root())) {
        *message = u"Cannot create %1, where precook runs are recorded. Check that the folder can be written."_s
                       .arg(QDir::toNativeSeparators(root()));
        return false;
    }
    const auto path = lockPath(stem);
#ifdef Q_OS_UNIX
    const int descriptor = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (descriptor < 0) {
        *message = u"Cannot open the precook lock %1. Check that the folder can be written."_s.arg(QDir::toNativeSeparators(path));
        return false;
    }
    if (::flock(descriptor, LOCK_EX | LOCK_NB) != 0) {
        char text[32] = {};
        const auto size = ::pread(descriptor, text, sizeof(text) - 1, 0);
        ::close(descriptor);
        const auto holder = size > 0 ? QByteArray(text, int(size)).trimmed().toLongLong() : 0;
        *message = holder > 0
            ? u"A precook of %1 is already running (pid %2). Follow it from the game's Shader preparation view or with anykyty-agent status."_s.arg(stem).arg(holder)
            : u"A precook of %1 is already running. Follow it from the game's Shader preparation view or with anykyty-agent status."_s.arg(stem);
        return false;
    }
    const auto text = QByteArray::number(qint64(::getpid())) + '\n';
    if (::ftruncate(descriptor, 0) == 0)
        (void)!::pwrite(descriptor, text.constData(), size_t(text.size()), 0);
    impl_->descriptor = descriptor;
    return true;
#else
    impl_->file = std::make_unique<QLockFile>(path);
    impl_->file->setStaleLockTime(0);
    if (impl_->file->tryLock(0))
        return true;
    qint64 holder = 0;
    QString host;
    QString app;
    impl_->file->getLockInfo(&holder, &host, &app);
    impl_->file.reset();
    *message = u"A precook of %1 is already running (pid %2). Follow it from the game's Shader preparation view or with anykyty-agent status."_s
                   .arg(stem).arg(holder);
    return false;
#endif
}

void RunLock::release()
{
#ifdef Q_OS_UNIX
    if (impl_->descriptor >= 0) {
        ::close(impl_->descriptor);
        impl_->descriptor = -1;
    }
#else
    impl_->file.reset();
#endif
}

} // namespace launcher
