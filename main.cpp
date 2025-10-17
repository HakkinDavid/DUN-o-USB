//
//

#include <QScrollBar>
#include <QApplication>
#include <QMainWindow>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QFormLayout>
#include <QSplitter>
#include <QGroupBox>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QLineEdit>
#include <QLabel>
#include <QListWidget>
#include <QInputDialog>
#include <QSpinBox>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QSerialPort>
#include <QSerialPortInfo>
#include <QProcess>
#include <QThread>
#include <QElapsedTimer>
#include <QRegularExpression>
#include <QFileDialog>
#include <QMessageBox>
#include <QDateTime>
#include <QMutex>
#include <QMutexLocker>
#include <functional>

struct CommandStep
{
    QString id;
    QString command;
    QString expected;
    bool useRegex = false;
    int timeoutMs = 20000;
    int retries = 0;
    QString description;
    QString condition;
    QString setVar;
    QString setValue;
};

static QString timePrefix()
{
    return QDateTime::currentDateTime().toString("HH:mm:ss");
}
static QString logLineText(const QString &s)
{
    return QString("[%1] %2").arg(timePrefix(), s);
}

class DUNController : public QObject
{
    Q_OBJECT
public:
    explicit DUNController(QObject *parent = nullptr)
        : QObject(parent), serial(new QSerialPort(this)) {}

    ~DUNController()
    {
        stopSequence();
    }

public slots:
    void configure(const QString &portName, int baud,
                   const QString &apn, const QString &pppUser, const QString &pppPass, const QString &sudoAskPass, const QProcessEnvironment &sudoEnv)
    {
        QMutexLocker lk(&cfgMutex);
        cfg_port = portName;
        cfg_baud = baud;
        cfg_apn = apn;
        cfg_pppUser = pppUser;
        cfg_pppPass = pppPass;
        cfg_sudoAskPass = sudoAskPass;
        cfg_sudoEnv = sudoEnv;
    }
    void runSequence(const QList<CommandStep> &sequence)
    {
        emit log(logLineText("=== Automatic DUN diagnosis (start) ==="));
        context.clear();

        if (!prepareSerial())
            return;

        for (const CommandStep &step : sequence)
        {
            if (stopped)
                break;

            if (!evaluateCondition(step.condition))
            {
                emit log(logLineText(QString("Skipping step %1 (condition false: %2)")
                                         .arg(step.id, step.condition)));
                continue;
            }

            emit log(logLineText(QString(">> %1").arg(step.description)));
            bool ok = executeStep(step);

            context[step.id + "_ok"] = ok ? "1" : "0";
            if (ok && !step.setVar.isEmpty())
                context[step.setVar] = step.setValue.isEmpty() ? "1" : step.setValue;

            if (!ok)
            {
                emit log(logLineText(QString("[!] Step failed: %1").arg(step.command)));
                break;
            }
        }

        emit log(logLineText("=== End of DUN diagnosis ==="));
        emit log(logLineText("=== Starting PPP daemon ==="));
        startPppd();
        emit log(logLineText("=== Terminating PPP daemon ==="));
        serial->close();
        emit finished(true);
    }

    void stopSequence()
    {
        stopped = true;
        if (serial && serial->isOpen())
        {
            serial->close();
            emit log(logLineText("[*] Serial port closed (stop)."));
        }
        if (pppProcess)
        {
            pppProcess->kill();
            pppProcess->waitForFinished(3000);
            delete pppProcess;
            pppProcess = nullptr;
            emit log(logLineText("[*] pppd stopped (stop)."));
        }
    }

    void stopOnlyPppd()
    {
        // Stop only the PPP daemon if running
        if (pppProcess)
        {
            emit log(logLineText("[*] Stopping PPP daemon (user request)..."));
            pppProcess->kill();
            pppProcess->waitForFinished(3000);
            delete pppProcess;
            pppProcess = nullptr;
            emit log(logLineText("[*] pppd stopped (stopOnlyPppd)."));
        }
        else
        {
            emit log(logLineText("[*] No PPP daemon running."));
        }
    }

signals:
    void log(const QString &txt);
    void finished(bool success);

private:
    QSerialPort *serial;
    QProcess *pppProcess = nullptr;
    QString lastBuffer;
    QMutex cfgMutex;
    QString cfg_port;
    int cfg_baud = 115200;
    QString cfg_apn;
    QString cfg_pppUser;
    QString cfg_pppPass;
    QString cfg_sudoAskPass;
    QProcessEnvironment cfg_sudoEnv;
    bool stopped = false;
    QMap<QString, QString> context;

    bool prepareSerial()
    {
        if (!serial)
            return false;
        serial->setPortName(cfg_port);
        serial->setBaudRate(cfg_baud);
        serial->setDataBits(QSerialPort::Data8);
        serial->setParity(QSerialPort::NoParity);
        serial->setStopBits(QSerialPort::OneStop);
        serial->setFlowControl(QSerialPort::NoFlowControl);
        if (!serial->open(QIODevice::ReadWrite))
        {
            emit log(logLineText(QString("[!] Could not open port %1: %2").arg(cfg_port, serial->errorString())));
            return false;
        }
        serial->clear(QSerialPort::AllDirections);
        return true;
    }

    QString autodetectPort()
    {
        const auto infos = QSerialPortInfo::availablePorts();
        for (const QSerialPortInfo &pi : infos)
        {
            QString name = pi.portName();
            if (!name.contains("usbmodem", Qt::CaseInsensitive))
                continue;
            QSerialPort probe;
            probe.setPortName(name);
            probe.setBaudRate(115200);
            probe.setDataBits(QSerialPort::Data8);
            probe.setParity(QSerialPort::NoParity);
            probe.setStopBits(QSerialPort::OneStop);
            probe.setFlowControl(QSerialPort::SoftwareControl);
            if (!probe.open(QIODevice::ReadWrite))
                continue;
            probe.clear(QSerialPort::AllDirections);
            probe.write("AT\r");
            probe.flush();
            if (probe.waitForReadyRead(1500))
            {
                QByteArray r = probe.readAll();
                probe.waitForReadyRead(200);
                r += probe.readAll();
                if (r.contains("OK"))
                {
                    probe.close();
                    return name;
                }
            }
            probe.close();
        }
        return QString();
    }

    bool evaluateCondition(const QString &cond)
    {
        if (cond.trimmed().isEmpty())
            return true;

        QString expr = cond;
        for (auto it = context.constBegin(); it != context.constEnd(); ++it)
            expr.replace(it.key(), it.value(), Qt::CaseSensitive);

        auto evalSingle = [&](QString token) -> bool
        {
            token = token.trimmed();
            if (token.startsWith('!'))
            {
                QString var = token.mid(1);
                return context.value(var) != "1";
            }
            if (token.contains("=="))
            {
                auto parts = token.split("==");
                if (parts.size() == 2)
                    return parts[0].trimmed() == parts[1].trimmed();
            }
            if (token.contains("!="))
            {
                auto parts = token.split("!=");
                if (parts.size() == 2)
                    return parts[0].trimmed() != parts[1].trimmed();
            }
            return context.value(token.trimmed()) == "1";
        };

        QStringList orParts = expr.split("||");
        for (QString orPart : orParts)
        {
            QStringList andParts = orPart.split("&&");
            bool andOk = true;
            for (QString andPart : andParts)
                andOk &= evalSingle(andPart);
            if (andOk)
                return true;
        }
        return false;
    }

    bool executeStep(const CommandStep &step)
    {
        lastBuffer.clear();
        QString reason;
        int attempt = 0;

        auto substituteVars = [&](QString text) -> QString
        {
            QRegularExpression re(R"(\$\{([A-Za-z0-9_]+)\})");
            QRegularExpressionMatchIterator i = re.globalMatch(text);
            while (i.hasNext())
            {
                QRegularExpressionMatch m = i.next();
                QString var = m.captured(1);
                QString val;
                if (context.contains(var))
                    val = context.value(var);
                else if (var == "APN")
                    val = cfg_apn;
                else if (var == "USER")
                    val = cfg_pppUser;
                else if (var == "PASS")
                    val = cfg_pppPass;
                else
                    val = "";
                text.replace(m.captured(0), val);
            }
            return text;
        };

        if (step.command.trimmed().toUpper() == "SLEEP")
        {
            emit log(logLineText(QString("⏱️ %1 (sleep %2 ms)").arg(step.description).arg(step.timeoutMs)));
            QThread::msleep(step.timeoutMs);
            return true;
        }

        while (attempt <= step.retries && !stopped)
        {
            bool isHostMessage = true;
            QString outCmd = substituteVars(step.command);

            QByteArray cmdBytes = (outCmd + "\r").toLocal8Bit();
            serial->write(cmdBytes);
            serial->flush();

            QElapsedTimer timer;
            timer.start();
            QByteArray accum;
            QStringList allLines;

            while (timer.elapsed() < step.timeoutMs && !stopped)
            {
                if (serial->waitForReadyRead(200))
                {
                    QByteArray chunk = serial->readAll();
                    accum += chunk;

                    QStringList lines = QString::fromLocal8Bit(chunk).split(QRegularExpression("[\r\n]"), Qt::KeepEmptyParts);
                    for (const QString &line : lines)
                    {
                        if (!line.isEmpty())
                        {
                            emit log(logLineText(QString("%1: %2").arg(isHostMessage ? QString("💻") : QString("🛰️")).arg(line)));
                            allLines << line;
                            isHostMessage = !isHostMessage;
                        }
                    }
                }
            }

            QString accumStr = QString::fromLocal8Bit(accum);
            lastBuffer = accumStr;

            QString expectedPattern = substituteVars(step.expected);
            bool matched = false;
            QStringList captureGroups;
            if (step.useRegex)
            {
                QRegularExpression re(expectedPattern);
                QRegularExpressionMatch m = re.match(accumStr);
                matched = m.hasMatch();
                if (!matched)
                    reason = QString("%1 does not match pattern %2 [RegularExpression]").arg(accumStr, expectedPattern);
                if (matched)
                {
                    for (int i = 1; i <= re.captureCount(); ++i)
                        captureGroups << m.captured(i);
                }
            }
            else
            {
                matched = accumStr.contains(expectedPattern);
                if (!matched)
                    reason = QString("%1 does not match pattern %2 [Literal]").arg(accumStr, expectedPattern);
            }

            if (matched)
            {
                emit log(logLineText(QString("✅ Correct")));
                context[step.id + "_ok"] = "1";
                if (!step.setVar.isEmpty())
                {
                    if (step.useRegex && !captureGroups.isEmpty())
                        context[step.setVar] = captureGroups.value(0);
                    else
                        context[step.setVar] = step.setValue.isEmpty() ? "1" : step.setValue;
                }
                if (step.useRegex && !captureGroups.isEmpty())
                {
                    for (int i = 0; i < captureGroups.size(); ++i)
                        context[QString("%1_%2").arg(step.setVar.isEmpty() ? "CAP" : step.setVar).arg(i + 1)] = captureGroups.at(i);
                }
                return true;
            }

            emit log(logLineText(QString("⚠️ ERROR (timeout or no match) for: %1 (attempt %2/%3), reason: %4")
                                     .arg(outCmd)
                                     .arg(attempt + 1)
                                     .arg(step.retries + 1)
                                     .arg(reason)));

            attempt++;
            if (attempt <= step.retries)
            {
                emit log(logLineText("⏳ Retrying..."));
                QThread::msleep(500);
            }
        }

        context[step.id + "_ok"] = "0";
        return false;
    }

    bool startPppd()
    {
        if (pppProcess)
        {
            emit log(logLineText("[!] pppd was already running"));
            return true;
        }
        QString port = cfg_port.startsWith("/dev/") ? cfg_port : "/dev/" + cfg_port;
        QString baud = QString::number(cfg_baud);
        QString user = cfg_pppUser;
        QString pass = cfg_pppPass;
        QString pppdPath = "sudo";
        QStringList args;
        args << "-A" << "/usr/sbin/pppd"
             << port
             << QString::number(cfg_baud)
             << "noauth"
             << "nodefaultroute"
             << "usepeerdns"
             << "persist"
             << "debug"
             << "dump"
             << "nodetach"
             << "logfd" << "2";
        if (!cfg_pppUser.isEmpty())
            args << "user" << cfg_pppUser;
        if (!cfg_pppPass.isEmpty())
            args << "password" << cfg_pppPass;

        pppProcess = new QProcess(this);
        pppProcess->setProcessEnvironment(cfg_sudoEnv);
        connect(pppProcess, &QProcess::readyReadStandardOutput, this, [=]()
                {
            QByteArray out = pppProcess->readAllStandardOutput();
            if (!out.isEmpty())
            {
                QStringList lines = QString::fromLocal8Bit(out).split(QRegularExpression("[\r\n]"), Qt::SkipEmptyParts);
                for (const QString &line : lines)
                    emit log(logLineText(QString("💾 %1").arg(line)));
            } });
        connect(pppProcess, &QProcess::readyReadStandardError, this, [=]()
                {
            QByteArray out = pppProcess->readAllStandardError();
            if (!out.isEmpty())
            {
                QStringList lines = QString::fromLocal8Bit(out).split(QRegularExpression("[\r\n]"), Qt::SkipEmptyParts);
                for (const QString &line : lines)
                    emit log(logLineText(QString("💾 %1").arg(line)));
            } });
        connect(pppProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [=](int code, QProcess::ExitStatus st)
                {
            Q_UNUSED(st);
            emit log(logLineText(QString("[*] pppd finished (%1)").arg(code)));
            pppProcess->deleteLater();
            pppProcess = nullptr; });
        emit log(logLineText(QString("Executing: %1 %2").arg(pppdPath, args.join(' '))));
        pppProcess->start(pppdPath, args);
        bool started = pppProcess->waitForStarted(3000);
        if (!started)
        {
            emit log(logLineText(QString("[!] Could not start pppd (check permissions). Error: %1").arg(pppProcess->errorString())));
            delete pppProcess;
            pppProcess = nullptr;
            return false;
        }
        return true;
    }

    bool checkIfPpp0()
    {
        QProcess p;
        p.start("ifconfig", QStringList() << "ppp0");
        p.waitForFinished(1500);
        QByteArray out = p.readAllStandardOutput();
        QByteArray err = p.readAllStandardError();
        if (out.contains("ppp0") || !out.isEmpty())
            return true;
        QProcess p2;
        p2.start("ifconfig");
        p2.waitForFinished(1500);
        QString all = QString::fromLocal8Bit(p2.readAllStandardOutput());
        return all.contains("ppp0");
    }
};

class StepEditorDialog : public QDialog
{
    Q_OBJECT
public:
    StepEditorDialog(QWidget *parent = nullptr) : QDialog(parent)
    {
        setWindowTitle("Edit Step");
        QVBoxLayout *v = new QVBoxLayout(this);
        QFormLayout *f = new QFormLayout();
        cmdEdit = new QLineEdit();
        f->addRow("Command (e.g. ATZ):", cmdEdit);
        expectedEdit = new QLineEdit();
        f->addRow("Expected response (text or regex):", expectedEdit);
        regexBox = new QCheckBox("Interpret as regex");
        timeoutSpin = new QSpinBox();
        timeoutSpin->setRange(100, 120000);
        timeoutSpin->setValue(20000);
        f->addRow("Timeout (ms):", timeoutSpin);
        retriesSpin = new QSpinBox();
        retriesSpin->setRange(0, 10);
        retriesSpin->setValue(0);
        f->addRow("Retries:", retriesSpin);
        descEdit = new QLineEdit();
        f->addRow("Description (optional):", descEdit);
        v->addLayout(f);
        v->addWidget(regexBox);
        QDialogButtonBox *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        connect(bb, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
        v->addWidget(bb);
    }
    void setFromStep(const CommandStep &s)
    {
        cmdEdit->setText(s.command);
        expectedEdit->setText(s.expected);
        regexBox->setChecked(s.useRegex);
        timeoutSpin->setValue(s.timeoutMs);
        retriesSpin->setValue(s.retries);
        descEdit->setText(s.description);
    }
    CommandStep toStep() const
    {
        CommandStep s;
        s.command = cmdEdit->text().trimmed();
        s.expected = expectedEdit->text();
        s.useRegex = regexBox->isChecked();
        s.timeoutMs = timeoutSpin->value();
        s.retries = retriesSpin->value();
        s.description = descEdit->text();
        return s;
    }

private:
    QLineEdit *cmdEdit;
    QLineEdit *expectedEdit;
    QCheckBox *regexBox;
    QSpinBox *timeoutSpin;
    QSpinBox *retriesSpin;
    QLineEdit *descEdit;
};

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    MainWindow(QWidget *parent = nullptr) : QMainWindow(parent)
    {
        setWindowTitle("Dial Up Networking over Universal Serial Bus (DUNoUSB)");
        resize(1100, 700);

        QWidget *central = new QWidget(this);
        QHBoxLayout *h = new QHBoxLayout(central);

        QVBoxLayout *left = new QVBoxLayout();
        QGroupBox *cfgBox = new QGroupBox("Configuration");
        QFormLayout *cfgForm = new QFormLayout();
        portEdit = new QLineEdit();
        baudEdit = new QLineEdit("115200");
        apnEdit = new QLineEdit("internet.itelcel.com");
        userEdit = new QLineEdit();
        passEdit = new QLineEdit();
        passEdit->setEchoMode(QLineEdit::Password);
        sudoAskpassEdit = new QLineEdit("/opt/homebrew/bin/ssh-askpass");
        cfgForm->addRow("Port (e.g. cu.usbmodem101):", portEdit);
        cfgForm->addRow("Baudrate (bps):", baudEdit);
        cfgForm->addRow("APN:", apnEdit);
        cfgForm->addRow("PPP User:", userEdit);
        cfgForm->addRow("PPP Password:", passEdit);
        cfgForm->addRow("SUDO_ASKPASS path:", sudoAskpassEdit);
        cfgBox->setLayout(cfgForm);
        left->addWidget(cfgBox);

        QPushButton *autoBtn = new QPushButton("Autodetect /dev/cu.usbmodem* port");
        connect(autoBtn, &QPushButton::clicked, this, &MainWindow::onAutodetect);
        left->addWidget(autoBtn);

        QGroupBox *seqBox = new QGroupBox("Command sequence");
        QVBoxLayout *seqV = new QVBoxLayout();
        seqList = new QListWidget();
        seqList->setSelectionMode(QAbstractItemView::SingleSelection);
        seqV->addWidget(seqList);
        QHBoxLayout *seqButtons = new QHBoxLayout();
        QPushButton *addBtn = new QPushButton("Add");
        QPushButton *editBtn = new QPushButton("Edit");
        QPushButton *rmBtn = new QPushButton("Remove");
        QPushButton *upBtn = new QPushButton("↑");
        QPushButton *downBtn = new QPushButton("↓");
        seqButtons->addWidget(addBtn);
        seqButtons->addWidget(editBtn);
        seqButtons->addWidget(rmBtn);
        seqButtons->addWidget(upBtn);
        seqButtons->addWidget(downBtn);
        seqV->addLayout(seqButtons);
        seqBox->setLayout(seqV);
        left->addWidget(seqBox, 2);

        QHBoxLayout *runRow = new QHBoxLayout();
        startBtn = new QPushButton("Start diagnosis");
        stopBtn = new QPushButton("Stop diagnosis");
        stopBtn->setEnabled(false);
        runRow->addWidget(startBtn);
        runRow->addWidget(stopBtn);

        // Add new Stop PPP daemon button
        stopPppBtn = new QPushButton("Stop PPP daemon");
        stopPppBtn->setEnabled(true);
        runRow->addWidget(stopPppBtn);
        connect(stopPppBtn, &QPushButton::clicked, this, &MainWindow::onStopPppd);

        left->addLayout(runRow);

        left->addStretch();

        QVBoxLayout *right = new QVBoxLayout();
        QLabel *logLabel = new QLabel("Log");
        logs = new QPlainTextEdit();
        logs->setReadOnly(true);
        right->addWidget(logLabel);
        right->addWidget(logs);

        h->addLayout(left, 1);
        h->addLayout(right, 2);
        setCentralWidget(central);

        controller = new DUNController();
        workerThread = new QThread(this);
        controller->moveToThread(workerThread);
        connect(workerThread, &QThread::finished, controller, &QObject::deleteLater);
        connect(controller, &DUNController::log, this, &MainWindow::appendLog);
        connect(controller, &DUNController::finished, this, &MainWindow::onFinished);
        workerThread->start();

        connect(addBtn, &QPushButton::clicked, this, &MainWindow::onAddStep);
        connect(editBtn, &QPushButton::clicked, this, &MainWindow::onEditStep);
        connect(rmBtn, &QPushButton::clicked, this, &MainWindow::onRemoveStep);
        connect(upBtn, &QPushButton::clicked, this, &MainWindow::onMoveUp);
        connect(downBtn, &QPushButton::clicked, this, &MainWindow::onMoveDown);
        connect(startBtn, &QPushButton::clicked, this, &MainWindow::onStart);
        connect(stopBtn, &QPushButton::clicked, this, &MainWindow::onStop);

        populateDefaultSequence();
        refreshSeqList();

        auto ports = QSerialPortInfo::availablePorts();
        for (const QSerialPortInfo &pi : ports)
        {
            if (pi.portName().contains("usbmodem"))
            {
                portEdit->setText(pi.portName());
                break;
            }
        }
    }

    ~MainWindow()
    {
        if (workerThread->isRunning())
        {
            controller->stopSequence();
            workerThread->quit();
            workerThread->wait();
        }
        else
        {
            delete controller;
        }
    }

private slots:
    void appendLog(const QString &txt)
    {
        logs->appendPlainText(txt);
        logs->verticalScrollBar()->setValue(logs->verticalScrollBar()->maximum());
    }

    void onAutodetect()
    {
        appendLog(logLineText(">> Autodetecting ports..."));
        QString found;
        const auto infos = QSerialPortInfo::availablePorts();
        for (const QSerialPortInfo &pi : infos)
        {
            if (pi.portName().contains("usbmodem"))
            {
                QSerialPort probe;
                probe.setPort(pi);
                probe.setBaudRate(115200);
                if (!probe.open(QIODevice::ReadWrite))
                    continue;
                probe.clear(QSerialPort::AllDirections);
                probe.write("AT\r");
                probe.flush();
                if (probe.waitForReadyRead(1200))
                {
                    QByteArray r = probe.readAll();
                    probe.waitForReadyRead(200);
                    r += probe.readAll();
                    QString s = QString::fromLocal8Bit(r);
                    if (s.contains("OK"))
                    {
                        found = pi.portName();
                        probe.close();
                        break;
                    }
                }
                probe.close();
            }
        }
        if (!found.isEmpty())
        {
            portEdit->setText(found);
            appendLog(logLineText(QString("[+] Port detected: %1").arg(found)));
        }
        else
        {
            appendLog(logLineText("[!] No /dev/cu.usbmodem* port detected"));
        }
    }

    void onAddStep()
    {
        StepEditorDialog dlg(this);
        if (dlg.exec() == QDialog::Accepted)
        {
            CommandStep s = dlg.toStep();
            seq.append(s);
            refreshSeqList();
        }
    }
    void onEditStep()
    {
        int idx = seqList->currentRow();
        if (idx < 0 || idx >= seq.size())
            return;
        StepEditorDialog dlg(this);
        dlg.setFromStep(seq.at(idx));
        if (dlg.exec() == QDialog::Accepted)
        {
            seq[idx] = dlg.toStep();
            refreshSeqList();
        }
    }
    void onRemoveStep()
    {
        int idx = seqList->currentRow();
        if (idx < 0)
            return;
        seq.removeAt(idx);
        refreshSeqList();
    }
    void onMoveUp()
    {
        int idx = seqList->currentRow();
        if (idx > 0)
        {
            seq.swapItemsAt(idx, idx - 1);
            refreshSeqList();
            seqList->setCurrentRow(idx - 1);
        }
    }
    void onMoveDown()
    {
        int idx = seqList->currentRow();
        if (idx >= 0 && idx < seq.size() - 1)
        {
            seq.swapItemsAt(idx, idx + 1);
            refreshSeqList();
            seqList->setCurrentRow(idx + 1);
        }
    }

    void onStart()
    {
        QString port = portEdit->text().trimmed();
        int baud = baudEdit->text().toInt();
        QString apn = apnEdit->text().trimmed();
        QString user = userEdit->text().trimmed();
        QString pass = passEdit->text();
        QString sudoAskPass = sudoAskpassEdit->text().trimmed();

        if (port.isEmpty())
        {
            QMessageBox::warning(this, "Missing port", "Specify a serial port or use Autodetect.");
            return;
        }

        {
            QProcess sudoCheck;
            sudoEnv.insert("SUDO_ASKPASS", sudoAskPass);
            sudoCheck.setProcessEnvironment(sudoEnv);
            sudoCheck.start("sudo", QStringList() << "-A" << "/bin/echo" << "Permission granted.");
            bool finished = sudoCheck.waitForFinished(5000);
            QByteArray output = sudoCheck.readAllStandardOutput();
            QByteArray error = sudoCheck.readAllStandardError();
            if (!finished || !output.contains("Permission granted."))
            {
                QMessageBox::critical(this, "Sudo failed",
                                      QString("Could not obtain sudo permission.\nOutput: %1\nError: %2")
                                          .arg(QString::fromLocal8Bit(output), QString::fromLocal8Bit(error)));
                return;
            }
        }

        QMetaObject::invokeMethod(controller, "configure",
                                  Qt::QueuedConnection,
                                  Q_ARG(QString, port),
                                  Q_ARG(int, baud),
                                  Q_ARG(QString, apn),
                                  Q_ARG(QString, user),
                                  Q_ARG(QString, pass),
                                  Q_ARG(QString, sudoAskPass),
                                  Q_ARG(QProcessEnvironment, sudoEnv));

        startBtn->setEnabled(false);
        stopBtn->setEnabled(true);

        QMetaObject::invokeMethod(controller, "runSequence", Qt::QueuedConnection, Q_ARG(QList<CommandStep>, seq));
    }

    void onStop()
    {
        appendLog(logLineText(">> Stop requested..."));
        QMetaObject::invokeMethod(controller, "stopSequence", Qt::QueuedConnection);
        startBtn->setEnabled(true);
        stopBtn->setEnabled(false);
    }

    void onFinished(bool success)
    {
        appendLog(logLineText(QString(">>> Sequence finished. Success: %1").arg(success ? "yes" : "no")));
        startBtn->setEnabled(true);
        stopBtn->setEnabled(false);
    }

    void onStopPppd()
    {
        // Only stop PPP daemon, not the diagnosis sequence
        appendLog(logLineText(">> Stop PPP daemon requested..."));
        // Use queued connection to safely interact with controller in its thread
        QMetaObject::invokeMethod(this, [this]()
                                  {
            if (controller) {
                // We need to access pppProcess only, not stop the whole sequence
                // So, we implement a lambda that checks and stops pppProcess if running
                // This code must run in the controller's thread
                QMetaObject::invokeMethod(controller, [this]() {
                    DUNController *ctrl = controller;
                    // Access pppProcess via controller pointer
                    // We need to use QObject::findChild or make pppProcess accessible
                    // Instead, let's add a method to safely stop only PPP process
                    // For now, try dynamic_cast and static_cast
                    // But since pppProcess is private, we need a public slot in DUNController
                    // So, we will add a public slot stopOnlyPppd() in DUNController and call it here
                }, Qt::QueuedConnection);
            } }, Qt::QueuedConnection);
        // Actually, we must expose a slot in DUNController, so see below for declaration and connection
        QMetaObject::invokeMethod(controller, "stopOnlyPppd", Qt::QueuedConnection);
    }

private:
    QLineEdit *portEdit;
    QLineEdit *baudEdit;
    QLineEdit *apnEdit;
    QLineEdit *userEdit;
    QLineEdit *passEdit;
    QLineEdit *sudoAskpassEdit;
    QListWidget *seqList;
    QPlainTextEdit *logs;
    QPushButton *startBtn;
    QPushButton *stopBtn;
    QPushButton *stopPppBtn;
    QProcessEnvironment sudoEnv;

    DUNController *controller;
    QThread *workerThread;

    QList<CommandStep> seq;

    void populateDefaultSequence()
    {
        seq.clear();

        // ---------- Reset and basic check ----------
        seq.append({"reset", "ATZ", "OK", false, 1000, 0, "Modem reset"});
        seq.append({"id", "ATI", "OK", false, 1000, 0, "Modem identification"});
        seq.append({"reg", "AT+CREG?", "+CREG:", false, 2000, 0, "Checking network registration"});

        // ---------- GPRS status ----------
        seq.append({"gprs_check", "AT+CGATT?", "\\+CGATT: (\\d)", true, 2000, 0,
                    "Checking GPRS status", "", "GPRS_ATTACHED", "1"});

        // If not attached:
        seq.append({"gprs_attach", "AT+CGATT=1", "OK", false, 2000, 0,
                    "Attaching to GPRS", "GPRS_ATTACHED==0", "GPRS_ATTACHED", "1"});

        seq.append({"wait_gprs", "SLEEP", "", false, 2000, 0,
                    "Waiting for GPRS registration (2s)", "GPRS_ATTACHED==1"});

        // ---------- PDP context activation ----------
        seq.append({"pdp_act", "AT+CGACT=1,1", "AT+CGACT=1,1", false, 2000, 0,
                    "Activating PDP context 1", "GPRS_ATTACHED==1"});

        // ---------- APN configuration ----------
        seq.append({"set_apn", "AT+CGDCONT=1,\"IP\",\"${APN}\"", "OK|ERROR", true, 2000, 0,
                    "Configuring APN", "GPRS_ATTACHED==1"});

        // ---------- IP check ----------
        seq.append({"ip_check", "AT+CGPADDR=1", "+CGPADDR:", false, 2000, 0,
                    "Getting assigned IP address", "GPRS_ATTACHED==1"});

        // ---------- DUN dial ----------
        seq.append({"dial", "ATD*99#", "CONNECT", false, 1000, 0,
                    "Dialing *99# for DUN connection", "GPRS_ATTACHED==1"});
    }

    void refreshSeqList()
    {
        seqList->clear();
        for (const CommandStep &s : seq)
        {
            QString t = QString("%1  —  Expect: %2  —  timeout:%3ms  retries:%4")
                            .arg(s.command, s.expected, QString::number(s.timeoutMs), QString::number(s.retries));
            if (!s.description.isEmpty())
                t = s.description + "  |  " + t;
            seqList->addItem(t);
        }
    }
};

int main(int argc, char *argv[])
{
    QApplication a(argc, argv);
    MainWindow w;
    w.show();
    return a.exec();
}

#include "main.moc"