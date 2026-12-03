#include "steps_view.hpp"

#include "components.hpp"
#include "precook.hpp"

#include <QClipboard>
#include <QDesktopServices>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHeaderView>
#include <QPainter>
#include <QPainterPath>
#include <QScrollBar>
#include <QStyle>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

namespace launcher {
namespace {

QColor ink(const QString& state)
{
    if (state == "running") return QColor("#818CF8");
    if (state == "done") return QColor("#34D399");
    if (state == "failed") return QColor("#F87171");
    if (state == "skipped") return QColor("#A1A1AA");
    return QColor("#71717A");
}

QString label(const QString& state)
{
    if (state == "running") return "Running";
    if (state == "done") return "Done";
    if (state == "failed") return "Failed";
    if (state == "skipped") return "Skipped";
    return "Pending";
}

QLabel* loose(QLabel* label)
{
    QSizePolicy policy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    policy.setHeightForWidth(label->wordWrap());
    label->setSizePolicy(policy);
    label->setMinimumWidth(40);
    return label;
}

} // namespace

Elided::Elided(const QString& role, QWidget* parent) : QLabel(parent)
{
    setObjectName(role);
    setTextFormat(Qt::PlainText);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
}

void Elided::setFull(const QString& text)
{
    if (text == full_)
        return;
    full_ = text;
    fit();
}

QString Elided::full() const
{
    return full_;
}

QSize Elided::sizeHint() const
{
    const auto metrics = fontMetrics();
    return {metrics.horizontalAdvance(full_) + 2, metrics.height()};
}

QSize Elided::minimumSizeHint() const
{
    return {20, fontMetrics().height()};
}

void Elided::resizeEvent(QResizeEvent* event)
{
    QLabel::resizeEvent(event);
    fit();
}

void Elided::changeEvent(QEvent* event)
{
    QLabel::changeEvent(event);
    if (event->type() == QEvent::FontChange || event->type() == QEvent::StyleChange)
        fit();
}

void Elided::fit()
{
    const auto shown = fontMetrics().elidedText(full_, Qt::ElideRight, std::max(0, contentsRect().width()));
    QLabel::setText(shown);
    setToolTip(shown == full_ ? QString() : full_);
}

QString elapsedText(qint64 ms)
{
    return durationText(std::max<qint64>(0, ms / 1000));
}

PhaseIcon::PhaseIcon(QWidget* parent) : QWidget(parent)
{
    setFixedSize(sizeHint());
}

QSize PhaseIcon::sizeHint() const
{
    return {22, 22};
}

void PhaseIcon::setState(PhaseState state)
{
    if (state_ == state)
        return;
    state_ = state;
    update();
}

PhaseState PhaseIcon::state() const
{
    return state_;
}

void PhaseIcon::turn()
{
    angle_ = (angle_ + 30) % 360;
    update();
}

void PhaseIcon::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF box = QRectF(rect()).adjusted(2, 2, -2, -2);
    const QColor dark("#19191E");
    switch (state_) {
    case PhaseState::Done: {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#34D399"));
        painter.drawEllipse(box);
        QPainterPath check;
        check.moveTo(box.left() + box.width() * 0.27, box.top() + box.height() * 0.52);
        check.lineTo(box.left() + box.width() * 0.44, box.top() + box.height() * 0.69);
        check.lineTo(box.left() + box.width() * 0.74, box.top() + box.height() * 0.34);
        painter.setPen(QPen(dark, 2.2, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(check);
        break;
    }
    case PhaseState::Working: {
        const auto ring = box.adjusted(1.5, 1.5, -1.5, -1.5);
        painter.setPen(QPen(QColor(255, 255, 255, 28), 3));
        painter.drawEllipse(ring);
        painter.setPen(QPen(QColor("#818CF8"), 3, Qt::SolidLine, Qt::RoundCap));
        painter.drawArc(ring, (90 - angle_) * 16, -110 * 16);
        break;
    }
    case PhaseState::Paused: {
        const auto ring = box.adjusted(1, 1, -1, -1);
        painter.setPen(QPen(QColor("#FBBF24"), 2));
        painter.drawEllipse(ring);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#FBBF24"));
        const auto c = ring.center();
        painter.drawRoundedRect(QRectF(c.x() - 4, c.y() - 4.5, 2.6, 9), 1, 1);
        painter.drawRoundedRect(QRectF(c.x() + 1.4, c.y() - 4.5, 2.6, 9), 1, 1);
        break;
    }
    case PhaseState::Failed: {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#F87171"));
        painter.drawEllipse(box);
        painter.setPen(QPen(dark, 2.2, Qt::SolidLine, Qt::RoundCap));
        const auto c = box.center();
        painter.drawLine(QPointF(c.x() - 4, c.y() - 4), QPointF(c.x() + 4, c.y() + 4));
        painter.drawLine(QPointF(c.x() + 4, c.y() - 4), QPointF(c.x() - 4, c.y() + 4));
        break;
    }
    case PhaseState::Waiting:
        painter.setPen(QPen(QColor(255, 255, 255, 70), 2));
        painter.drawEllipse(box.adjusted(1, 1, -1, -1));
        break;
    }
}

StepsView::StepsView(QWidget* parent) : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(12);

    const auto status = panel();
    status.body->setSpacing(6);
    name_ = loose(text({}, "panelTitle", true));
    status.header->addWidget(name_, 1);
    origin_ = text({}, "muted");
    status.header->addWidget(origin_, 0, Qt::AlignRight);
    headline_ = loose(text({}, "statusLine", true));
    status.body->addWidget(headline_);
    overall_ = new QProgressBar;
    overall_->setObjectName("overall");
    overall_->setTextVisible(false);
    overall_->setFixedHeight(10);
    overall_->setRange(0, 1000);
    status.body->addWidget(overall_);
    auto* times = new QHBoxLayout;
    times->setSpacing(12);
    sub_ = loose(text({}, "muted", true));
    since_ = text({}, "muted");
    times->addWidget(sub_, 1);
    times->addWidget(since_, 0, Qt::AlignRight | Qt::AlignTop);
    status.body->addLayout(times);
    problem_ = loose(text({}, "warning", true));
    problem_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    status.body->addWidget(problem_);
    layout->addWidget(status.widget);

    const auto steps = panel();
    simple_ = steps.widget;
    steps.body->setContentsMargins(18, 18, 18, 18);
    steps.body->setSpacing(12);
    for (auto& row : phases_) {
        auto* line = new QHBoxLayout;
        line->setSpacing(12);
        row.icon = new PhaseIcon;
        line->addWidget(row.icon, 0, Qt::AlignTop);
        auto* words = new QVBoxLayout;
        words->setSpacing(2);
        row.title = loose(text({}, "phaseTitle", true));
        row.detail = loose(text({}, "muted", true));
        row.note = loose(text({}, "phaseNote", true));
        words->addWidget(row.title);
        words->addWidget(row.detail);
        words->addWidget(row.note);
        line->addLayout(words, 1);
        steps.body->addLayout(line);
    }
    layout->addWidget(simple_);

    advanced_ = new QTabWidget;
    advanced_->setObjectName("details");
    advanced_->setDocumentMode(false);
    advanced_->setUsesScrollButtons(false);

    auto* table = new QWidget;
    auto* tableBody = new QVBoxLayout(table);
    tableBody->setContentsMargins(12, 12, 12, 12);
    tableBody->setSpacing(8);
    list_ = new QTreeWidget;
    list_->setObjectName("steps");
    list_->setColumnCount(5);
    list_->setHeaderLabels({"#", "Step", "State", "Time", "Detail"});
    list_->setRootIsDecorated(false);
    list_->setUniformRowHeights(true);
    list_->setSelectionMode(QAbstractItemView::SingleSelection);
    list_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    list_->setTextElideMode(Qt::ElideRight);
    list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    list_->setSizeAdjustPolicy(QAbstractScrollArea::AdjustIgnored);
    list_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    list_->header()->setStretchLastSection(false);
    list_->header()->setSectionsMovable(false);
    for (int column = 0; column < 4; ++column)
        list_->header()->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    list_->header()->setSectionResizeMode(4, QHeaderView::Stretch);
    for (const auto& step : precook::steps()) {
        auto* row = new QTreeWidgetItem(list_);
        row->setText(0, QString::number(list_->indexOfTopLevelItem(row) + 1));
        row->setText(1, step.title);
        row->setText(2, label("pending"));
        row->setToolTip(1, step.title + "\nDouble-click to see its log.");
    }
    tableBody->addWidget(list_, 1);
    bar_ = new QProgressBar;
    bar_->setObjectName("overall");
    bar_->setTextVisible(false);
    bar_->setFixedHeight(8);
    bar_->setRange(0, 1000);
    tableBody->addWidget(bar_);
    auto* counts = new QHBoxLayout;
    counts->setSpacing(12);
    progress_ = new Elided("muted");
    total_ = new Elided("muted");
    total_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    total_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    counts->addWidget(progress_, 1);
    counts->addWidget(total_);
    tableBody->addLayout(counts);
    tableBody->addStretch();
    connect(list_, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
        const auto index = list_->indexOfTopLevelItem(item);
        follow_ = index == run_.current;
        showLog(index);
    });
    connect(list_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        const auto index = list_->indexOfTopLevelItem(item);
        follow_ = index == run_.current;
        showLog(index);
        advanced_->setCurrentIndex(1);
    });
    advanced_->addTab(table, "Steps");

    auto* output = new QWidget;
    auto* outputBody = new QVBoxLayout(output);
    outputBody->setContentsMargins(12, 12, 12, 12);
    outputBody->setSpacing(12);
    auto* outputHeader = new QHBoxLayout;
    outputHeader->setSpacing(12);
    logTitle_ = new Elided("panelTitle");
    logTitle_->setFull("No step has written a log yet");
    outputHeader->addWidget(logTitle_, 1);
    copyLog_ = button("Copy log");
    openLog_ = button("Open log file");
    outputHeader->addWidget(copyLog_);
    outputHeader->addWidget(openLog_);
    outputBody->addLayout(outputHeader);
    connect(copyLog_, &QPushButton::clicked, this, [this] { QGuiApplication::clipboard()->setText(log_->toPlainText()); });
    connect(openLog_, &QPushButton::clicked, this, [this] {
        if (!tailPath_.isEmpty())
            QDesktopServices::openUrl(QUrl::fromLocalFile(tailPath_));
    });
    log_ = new QPlainTextEdit;
    log_->setObjectName("log");
    log_->setReadOnly(true);
    log_->setMaximumBlockCount(4000);
    log_->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    log_->setWordWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
    log_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    log_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    outputBody->addWidget(log_, 1);
    advanced_->addTab(output, "Log");

    auto* info = new QWidget;
    auto* infoBody = new QVBoxLayout(info);
    infoBody->setContentsMargins(18, 12, 18, 12);
    infoBody->setSpacing(12);
    banner_ = loose(text({}, "notice", true));
    banner_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    infoBody->addWidget(banner_);
    facts_ = new QGridLayout;
    facts_->setHorizontalSpacing(18);
    facts_->setVerticalSpacing(6);
    facts_->setColumnStretch(1, 1);
    infoBody->addLayout(facts_);
    noFacts_ = text("Choose a game to see where its shaders are kept.", "muted", true);
    infoBody->addWidget(noFacts_);
    infoBody->addStretch();
    advanced_->addTab(info, "Info");

    layout->addWidget(advanced_, 1);
    layout->addStretch();
    advanced_->setVisible(false);

    connect(&clock_, &QTimer::timeout, this, [this] { tail(); });
    clock_.start(500);
    connect(&spin_, &QTimer::timeout, this, [this] {
        for (auto& row : phases_)
            if (row.icon->state() == PhaseState::Working)
                row.icon->turn();
    });
}

void StepsView::setAdvanced(bool advanced)
{
    if (advanced == advanced_->isVisible())
        return;
    simple_->setVisible(!advanced);
    advanced_->setVisible(advanced);
    static_cast<QVBoxLayout*>(layout())->setStretch(3, advanced ? 0 : 1);
    if (advanced) {
        fitTable();
        tailPos_ = 0;
        log_->clear();
        tail();
    }
}

void StepsView::fitTable()
{
    const auto rows = list_->topLevelItemCount();
    const auto row = list_->sizeHintForRow(0);
    if (row <= 0)
        return;
    const auto full = list_->header()->sizeHint().height() + row * rows + 2 * list_->frameWidth() + 2;
    list_->setMaximumHeight(full);
    list_->setMinimumHeight(std::min(full, list_->header()->sizeHint().height() + row * 4 + 2 * list_->frameWidth()));
}

void StepsView::showLog(int step)
{
    shown_ = step;
    tailPos_ = 0;
    tailPath_.clear();
    log_->clear();
    openLog_->setEnabled(false);
    copyLog_->setEnabled(false);
    if (step < 0 || step >= run_.steps.size()) {
        logTitle_->setFull("No step has written a log yet");
        return;
    }
    const auto& entry = run_.steps[step];
    logTitle_->setFull(QString("Step %1, %2").arg(step + 1).arg(entry.title));
    list_->setCurrentItem(list_->topLevelItem(step));
    tailPath_ = entry.logFile;
    openLog_->setEnabled(QFileInfo(tailPath_).isFile());
    copyLog_->setEnabled(!tailPath_.isEmpty());
    tail();
    log_->moveCursor(QTextCursor::End);
}

void StepsView::tail()
{
    if (tailPath_.isEmpty() || !advanced_->isVisible())
        return;
    QFile file(tailPath_);
    if (!file.open(QIODevice::ReadOnly))
        return;
    const auto size = file.size();
    constexpr qint64 window = 256 * 1024;
    if (size < tailPos_) {
        tailPos_ = 0;
        log_->clear();
    }
    const bool first = tailPos_ == 0 && log_->document()->isEmpty();
    auto from = tailPos_;
    if (first && size > window)
        from = size - window;
    if (size == from)
        return;
    file.seek(from);
    auto data = file.read(size - from);
    if (first && from > 0) {
        const auto newline = data.indexOf('\n');
        data = newline >= 0 ? data.mid(newline + 1) : QByteArray();
    }
    const auto end = data.lastIndexOf('\n');
    if (end < 0) {
        if (size - from > 65536) {
            tailPos_ = size;
            if (const auto kept = withoutProgress(data); !kept.isEmpty())
                log_->appendPlainText(kept);
        }
        return;
    }
    tailPos_ = from + end + 1;
    const auto kept = withoutProgress(data.left(end));
    if (kept.trimmed().isEmpty())
        return;
    const bool bottom = log_->verticalScrollBar()->value() >= log_->verticalScrollBar()->maximum() - 4;
    log_->appendPlainText(kept);
    if (bottom || first)
        log_->verticalScrollBar()->setValue(log_->verticalScrollBar()->maximum());
}

void StepsView::displaySummary(const StepsPage& page)
{
    const auto& summary = page.summary;
    name_->setText(page.heading);
    origin_->setText(page.origin);
    origin_->setVisible(!page.origin.isEmpty());
    headline_->setText(summary.headline);
    overall_->setValue(int(summary.fraction * 1000));
    overall_->setProperty("tone", summary.mode == ShaderMode::Failed ? "error"
                                  : summary.mode == ShaderMode::Paused || summary.mode == ShaderMode::Stopping ? "warning"
                                  : summary.mode == ShaderMode::Ready || summary.mode == ShaderMode::CheckFailed ? "success"
                                                                                                                 : "running");
    overall_->style()->unpolish(overall_);
    overall_->style()->polish(overall_);
    sub_->setText(summary.sub);
    sub_->setVisible(!summary.sub.isEmpty() && (summary.mode != ShaderMode::Fresh || page.problem.isEmpty()));
    since_->setText(summary.since);
    since_->setVisible(!summary.since.isEmpty());
    problem_->setText(page.problem);
    problem_->setToolTip(page.problem);
    name_->setToolTip(page.heading);
    problem_->setVisible(!page.problem.isEmpty());
    bool working = false;
    for (int i = 0; i < int(phases_.size()); ++i) {
        auto& row = phases_[i];
        const auto phase = i < summary.phases.size() ? summary.phases[i] : Phase{};
        row.icon->setState(phase.state);
        row.title->setText(phase.title);
        row.title->setProperty("tone", phase.state == PhaseState::Waiting && phase.detail.isEmpty() ? "quiet" : "");
        row.title->style()->unpolish(row.title);
        row.title->style()->polish(row.title);
        row.detail->setText(phase.detail);
        row.detail->setVisible(!phase.detail.isEmpty());
        row.note->setText(phase.note);
        row.note->setVisible(!phase.note.isEmpty());
        working |= phase.state == PhaseState::Working;
    }
    if (working && !spin_.isActive())
        spin_.start(90);
    else if (!working)
        spin_.stop();
}

void StepsView::displayFacts(const StepsPage& page)
{
    banner_->setText(page.banner);
    banner_->setVisible(!page.banner.isEmpty());
    while (factRows_.size() < page.facts.size()) {
        const auto line = int(factRows_.size());
        auto* key = text({}, "muted");
        auto* value = new Elided;
        value->setTextInteractionFlags(Qt::TextSelectableByMouse);
        facts_->addWidget(key, line, 0, Qt::AlignLeft | Qt::AlignTop);
        facts_->addWidget(value, line, 1);
        factRows_.append({key, value});
    }
    for (int i = 0; i < factRows_.size(); ++i) {
        const bool used = i < page.facts.size();
        const auto fact = used ? page.facts[i] : QString();
        const auto split = fact.indexOf("  ");
        factRows_[i].first->setText(split < 0 ? QString() : fact.left(split));
        factRows_[i].second->setFull(split < 0 ? fact : fact.mid(split + 2));
        factRows_[i].first->setVisible(used);
        factRows_[i].second->setVisible(used);
    }
    noFacts_->setVisible(page.facts.isEmpty());
}

void StepsView::displaySteps(const StepsPage& page)
{
    displayFacts(page);
    int done = 0;
    int skipped = 0;
    for (int i = 0; i < run_.steps.size() && i < list_->topLevelItemCount(); ++i) {
        const auto& step = run_.steps[i];
        auto* row = list_->topLevelItem(i);
        row->setText(1, step.title);
        row->setToolTip(1, step.title + "\nDouble-click to see its log.");
        row->setText(2, label(step.state));
        row->setForeground(2, ink(step.state));
        row->setText(3, step.state == "pending" && !step.elapsedMs ? QString() : elapsedText(step.elapsedMs));
        row->setText(4, step.detail);
        row->setToolTip(4, step.detail);
        done += step.state == "done";
        skipped += step.state == "skipped";
    }
    const bool any = done || skipped || run_.totalMs() > 0;
    total_->setFull(any ? QString("Total %1  ·  %2 done  ·  %3 skipped").arg(elapsedText(run_.totalMs())).arg(done).arg(skipped) : QString());
    total_->setVisible(any);
    const bool bar = run_.progress.valid() && run_.current >= 0;
    bar_->setVisible(bar);
    progress_->setVisible(bar);
    if (bar) {
        const auto fraction = double(run_.progress.done) / double(run_.progress.total);
        bar_->setValue(int(std::min(0.999, fraction) * 1000));
        auto text = QString("%1 / %2 %3  ·  %4 %")
                        .arg(groupedNumber(run_.progress.done), groupedNumber(run_.progress.total), run_.progress.unit)
                        .arg(int(fraction * 100));
        if (run_.progress.etaSeconds >= 0)
            text += "  ·  " + etaText(run_.progress.etaSeconds).toLower();
        progress_->setFull(text);
    } else {
        progress_->setFull({});
    }
    if (advanced_->isVisible())
        fitTable();
}

void StepsView::display(const StepsPage& page)
{
    const bool other = page.run.stem != run_.stem || page.run.game != run_.game ||
                       page.run.pid != run_.pid || page.run.startedAt != run_.startedAt;
    run_ = page.run;
    if (run_.steps.isEmpty()) {
        for (const auto& step : precook::steps()) {
            RunStep row;
            row.id = step.id;
            row.title = step.title;
            run_.steps.append(row);
        }
    }
    if (other) {
        follow_ = true;
        list_->setCurrentItem(nullptr);
        showLog(-1);
    }
    displaySummary(page);
    displaySteps(page);
    if (follow_ && run_.current >= 0 && run_.current != shown_) {
        showLog(run_.current);
    } else if (shown_ < 0 || (shown_ >= 0 && shown_ < run_.steps.size() && run_.steps[shown_].logFile != tailPath_)) {
        int last = shown_;
        if (shown_ < 0)
            for (int i = 0; i < run_.steps.size(); ++i)
                if (!run_.steps[i].logFile.isEmpty())
                    last = i;
        if (last >= 0)
            showLog(last);
    }
}

} // namespace launcher
