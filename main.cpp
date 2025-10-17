// main.cpp
// DUN-o-USB — single-file Qt application
// - Sequence editor (list of AT commands)
// - Serial comms forwarded to UI
// - Pattern matching per-step (regex or substring)
// - Retry logic
// - Starts pppd when CONNECT seen
// - Logs every step reproducing script messages
//
// Requirements: Qt (Core, Widgets, SerialPort), run as root or ensure pppd privileges.
//
// Compile with your CMake / qmake as usual.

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

// ------------------------ CommandStep ------------------------
struct CommandStep
{
    QString id;       // identificador opcional del paso
    QString command;  // texto del comando (o palabra clave especial)
    QString expected; // respuesta esperada
    bool useRegex = false;
    int timeoutMs = 20000;
    int retries = 0;
    QString description;
    QString condition; // expresión booleana para ejecutar condicionalmente
    QString setVar;    // nombre de variable a asignar si éxito
    QString setValue;  // valor asignado
};

// Helper string formatting for log lines (mimic script)
static QString timePrefix()
{
    return QDateTime::currentDateTime().toString("HH:mm:ss");
}
static QString logLineText(const QString &s)
{
    return QString("[%1] %2").arg(timePrefix(), s);
}

// ------------------------ DUNController ------------------------
// Runs in a worker thread; signals back to UI; controls serial + pppd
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
                   const QString &apn, const QString &pppUser, const QString &pppPass,
                   bool verboseLogging)
    {
        QMutexLocker lk(&cfgMutex);
        cfg_port = portName;
        cfg_baud = baud;
        cfg_apn = apn;
        cfg_pppUser = pppUser;
        cfg_pppPass = pppPass;
        cfg_verbose = verboseLogging;
    }
    // Run the provided sequence; this call is synchronous w.r.t. worker thread
    void runSequence(const QList<CommandStep> &sequence)
    {
        emit log(logLineText("=== Diagnóstico DUN automático (inicio) ==="));
        context.clear();

        if (!prepareSerial())
            return;

        for (const CommandStep &step : sequence)
        {
            if (stopped)
                break;

            // Evaluar condición
            if (!evaluateCondition(step.condition))
            {
                emit log(logLineText(QString("Saltando paso %1 (condición falsa: %2)")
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
                emit log(logLineText(QString("[!] Paso fallido: %1").arg(step.command)));
                break;
            }
        }

        emit log(logLineText("=== Fin del diagnóstico DUN ==="));
        emit log(logLineText("=== Comenzando el demonio de PPP ==="));
        startPppd();
        emit log(logLineText("=== Terminando el demonio de PPP ==="));
        serial->close();
        emit finished(true);
    }

    void stopSequence()
    {
        stopped = true;
        if (serial && serial->isOpen())
        {
            serial->close();
            emit log(logLineText("[*] Puerto serial cerrado (stop)."));
        }
        if (pppProcess)
        {
            pppProcess->kill();
            pppProcess->waitForFinished(3000);
            delete pppProcess;
            pppProcess = nullptr;
            emit log(logLineText("[*] pppd detenido (stop)."));
        }
    }

signals:
    void log(const QString &txt);
    void finished(bool success);

private:
    // members
    QSerialPort *serial;
    QProcess *pppProcess = nullptr;
    QString lastBuffer;
    QMutex cfgMutex;
    QString cfg_port;
    int cfg_baud = 115200;
    QString cfg_apn;
    QString cfg_pppUser;
    QString cfg_pppPass;
    bool cfg_verbose = false;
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
            emit log(logLineText(QString("[!] No se pudo abrir puerto %1: %2").arg(cfg_port, serial->errorString())));
            return false;
        }
        serial->clear(QSerialPort::AllDirections);
        return true;
    }

    // Attempt to autodetect like script: send "AT" to /dev/cu.usbmodem* and wait for OK
    QString autodetectPort()
    {
        const auto infos = QSerialPortInfo::availablePorts();
        for (const QSerialPortInfo &pi : infos)
        {
            QString name = pi.portName();
            // typical mac name like cu.usbmodem...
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
            // write AT and wait
            probe.write("AT\r");
            probe.flush();
            if (probe.waitForReadyRead(1500))
            {
                QByteArray r = probe.readAll();
                // read more if available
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
        // reemplazar variables del contexto
        for (auto it = context.constBegin(); it != context.constEnd(); ++it)
            expr.replace(it.key(), it.value(), Qt::CaseSensitive);

        // expresiones simples: VAR==value, VAR!=value, !VAR, VAR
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

        // Soporte para && y ||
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

    // Execute one step: send command, wait for expected (useRegex or substring), retries allowed, with variable substitution and improved logging/matching
    bool executeStep(const CommandStep &step)
    {
        lastBuffer.clear();
        QString reason;
        int attempt = 0;

        // Helper for variable substitution in commands and patterns
        auto substituteVars = [&](QString text) -> QString
        {
            // Look for ${VAR} and replace with context or config
            QRegularExpression re(R"(\$\{([A-Za-z0-9_]+)\})");
            QRegularExpressionMatchIterator i = re.globalMatch(text);
            while (i.hasNext())
            {
                QRegularExpressionMatch m = i.next();
                QString var = m.captured(1);
                QString val;
                // Prefer context, then config
                if (context.contains(var))
                    val = context.value(var);
                else if (var == "APN")
                    val = cfg_apn;
                else if (var == "USER")
                    val = cfg_pppUser;
                else if (var == "PASS")
                    val = cfg_pppPass;
                else
                    val = ""; // unknown
                text.replace(m.captured(0), val);
            }
            return text;
        };

        // Manejo especial de sleep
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

            // Enviar al puerto
            QByteArray cmdBytes = (outCmd + "\r").toLocal8Bit();
            serial->write(cmdBytes);
            serial->flush();

            // Temporizador de espera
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

                    // Mostrar cada línea recibida con emoji 🛰️ (cruda)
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

            // Evaluación de match con sustitución en expected
            QString expectedPattern = substituteVars(step.expected);
            bool matched = false;
            QStringList captureGroups;
            if (step.useRegex)
            {
                QRegularExpression re(expectedPattern);
                QRegularExpressionMatch m = re.match(accumStr);
                matched = m.hasMatch();
                if (!matched)
                    reason = QString("%1 no cumple con la forma %2 [RegularExpression]").arg(accumStr, expectedPattern);
                // Captura todos los grupos nombrados y numéricos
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
                    reason = QString("%1 no cumple con la forma %2 [Literal]").arg(accumStr, expectedPattern);
            }

            // Registro y setVar
            if (matched)
            {
                emit log(logLineText(QString("✅ Correcto")));
                context[step.id + "_ok"] = "1";
                // Guardar capturas si corresponde
                if (!step.setVar.isEmpty())
                {
                    if (step.useRegex && !captureGroups.isEmpty())
                        context[step.setVar] = captureGroups.value(0);
                    else
                        context[step.setVar] = step.setValue.isEmpty() ? "1" : step.setValue;
                }
                // Registrar todas las capturas en el contexto como VAR_n
                if (step.useRegex && !captureGroups.isEmpty())
                {
                    for (int i = 0; i < captureGroups.size(); ++i)
                        context[QString("%1_%2").arg(step.setVar.isEmpty() ? "CAP" : step.setVar).arg(i + 1)] = captureGroups.at(i);
                }
                return true;
            }

            // timeout o mismatch
            emit log(logLineText(QString("⚠️ ERROR (timeout o no match) para: %1 (intento %2/%3), motivo: %4")
                                     .arg(outCmd)
                                     .arg(attempt + 1)
                                     .arg(step.retries + 1)
                                     .arg(reason)));

            attempt++;
            if (attempt <= step.retries)
            {
                emit log(logLineText("⏳ Reintentando..."));
                QThread::msleep(500);
            }
        }

        context[step.id + "_ok"] = "0";
        return false;
    }

    // Inicia pppd mostrando la salida en tiempo real y construyendo el comando con argumentos actuales
    bool startPppd()
    {
        if (pppProcess)
        {
            emit log(logLineText("[!] pppd ya estaba en ejecución"));
            return true;
        }
        // Construir argumentos con sustitución de variables
        QString port = cfg_port.startsWith("/dev/") ? cfg_port : "/dev/" + cfg_port;
        QString baud = QString::number(cfg_baud);
        QString user = cfg_pppUser;
        QString pass = cfg_pppPass;
        // pppd solo pasa usuario/clave si se usan opciones de autenticación, pero agreguemos si están configurados
        QString pppdPath = "sudo"; // se ejecutará sudo
        QStringList args;
        args << "-A" << "pppd"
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
        // Establecer variable de entorno SUDO_ASKPASS
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("SUDO_ASKPASS", "/opt/homebrew/bin/ssh-askpass");
        pppProcess->setProcessEnvironment(env);
        // Volcado de salida en tiempo real, emoji 💾, sin archivos adicionales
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
        emit log(logLineText(QString("Ejecutando: %1 %2").arg(pppdPath, args.join(' '))));
        pppProcess->start(pppdPath, args);
        bool started = pppProcess->waitForStarted(3000);
        if (!started)
        {
            emit log(logLineText(QString("[!] No se pudo iniciar pppd (comprueba permisos). Error: %1").arg(pppProcess->errorString())));
            delete pppProcess;
            pppProcess = nullptr;
            return false;
        }
        return true;
    }

    bool checkIfPpp0()
    {
        // Run 'ifconfig ppp0' to check; simpler: run 'ifconfig' and search for ppp0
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

// ------------------------ Step editor dialog ------------------------
class StepEditorDialog : public QDialog
{
    Q_OBJECT
public:
    StepEditorDialog(QWidget *parent = nullptr) : QDialog(parent)
    {
        setWindowTitle("Editar Paso");
        QVBoxLayout *v = new QVBoxLayout(this);
        QFormLayout *f = new QFormLayout();
        cmdEdit = new QLineEdit();
        f->addRow("Comando (ej. ATZ):", cmdEdit);
        expectedEdit = new QLineEdit();
        f->addRow("Respuesta esperada (texto o regex):", expectedEdit);
        regexBox = new QCheckBox("Interpretar como regex");
        timeoutSpin = new QSpinBox();
        timeoutSpin->setRange(100, 120000);
        timeoutSpin->setValue(20000);
        f->addRow("Timeout (ms):", timeoutSpin);
        retriesSpin = new QSpinBox();
        retriesSpin->setRange(0, 10);
        retriesSpin->setValue(0);
        f->addRow("Reintentos:", retriesSpin);
        descEdit = new QLineEdit();
        f->addRow("Descripción (opcional):", descEdit);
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

// ------------------------ MainWindow ------------------------
class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    MainWindow(QWidget *parent = nullptr) : QMainWindow(parent)
    {
        setWindowTitle("Dial Up Networking over USB");
        resize(1100, 700);

        QWidget *central = new QWidget(this);
        QHBoxLayout *h = new QHBoxLayout(central);

        // left: controls & sequence editor
        QVBoxLayout *left = new QVBoxLayout();
        // connection config group
        QGroupBox *cfgBox = new QGroupBox("Configuración");
        QFormLayout *cfgForm = new QFormLayout();
        portEdit = new QLineEdit();
        baudEdit = new QLineEdit("115200");
        apnEdit = new QLineEdit("internet.itelcel.com");
        userEdit = new QLineEdit();
        passEdit = new QLineEdit();
        passEdit->setEchoMode(QLineEdit::Password);
        verboseCheck = new QCheckBox("Logging extendido");
        cfgForm->addRow("Puerto (ej. cu.usbmodem101):", portEdit);
        cfgForm->addRow("Velocidad (bps):", baudEdit);
        cfgForm->addRow("APN:", apnEdit);
        cfgForm->addRow("Usuario PPP:", userEdit);
        cfgForm->addRow("Contraseña PPP:", passEdit);
        cfgForm->addRow(verboseCheck);
        cfgBox->setLayout(cfgForm);
        left->addWidget(cfgBox);

        // autodetect button
        QPushButton *autoBtn = new QPushButton("Autodetectar puerto /dev/cu.usbmodem*");
        connect(autoBtn, &QPushButton::clicked, this, &MainWindow::onAutodetect);
        left->addWidget(autoBtn);

        // sequence list and controls
        QGroupBox *seqBox = new QGroupBox("Secuencia de comandos (editable)");
        QVBoxLayout *seqV = new QVBoxLayout();
        seqList = new QListWidget();
        seqList->setSelectionMode(QAbstractItemView::SingleSelection);
        seqV->addWidget(seqList);
        QHBoxLayout *seqButtons = new QHBoxLayout();
        QPushButton *addBtn = new QPushButton("Añadir");
        QPushButton *editBtn = new QPushButton("Editar");
        QPushButton *rmBtn = new QPushButton("Eliminar");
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

        // run/stop buttons
        QHBoxLayout *runRow = new QHBoxLayout();
        startBtn = new QPushButton("Iniciar diagnóstico");
        stopBtn = new QPushButton("Detener diagnóstico");
        stopBtn->setEnabled(false);
        runRow->addWidget(startBtn);
        runRow->addWidget(stopBtn);
        left->addLayout(runRow);

        // spacer
        left->addStretch();

        // right: logs
        QVBoxLayout *right = new QVBoxLayout();
        QLabel *logLabel = new QLabel("Registro");
        logs = new QPlainTextEdit();
        logs->setReadOnly(true);
        right->addWidget(logLabel);
        right->addWidget(logs);

        h->addLayout(left, 1);
        h->addLayout(right, 2);
        setCentralWidget(central);

        // DUN controller + thread
        controller = new DUNController();
        workerThread = new QThread(this);
        controller->moveToThread(workerThread);
        connect(workerThread, &QThread::finished, controller, &QObject::deleteLater);
        // forward logs to UI
        connect(controller, &DUNController::log, this, &MainWindow::appendLog);
        connect(controller, &DUNController::finished, this, &MainWindow::onFinished);
        workerThread->start();

        // wire buttons
        connect(addBtn, &QPushButton::clicked, this, &MainWindow::onAddStep);
        connect(editBtn, &QPushButton::clicked, this, &MainWindow::onEditStep);
        connect(rmBtn, &QPushButton::clicked, this, &MainWindow::onRemoveStep);
        connect(upBtn, &QPushButton::clicked, this, &MainWindow::onMoveUp);
        connect(downBtn, &QPushButton::clicked, this, &MainWindow::onMoveDown);
        connect(startBtn, &QPushButton::clicked, this, &MainWindow::onStart);
        connect(stopBtn, &QPushButton::clicked, this, &MainWindow::onStop);

        // populate default sequence identical to script
        populateDefaultSequence();
        refreshSeqList();

        // autofill first serial port name if available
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
        appendLog(logLineText(">> Autodetección de puertos..."));
        // simple detection like script
        QString found;
        const auto infos = QSerialPortInfo::availablePorts();
        for (const QSerialPortInfo &pi : infos)
        {
            if (pi.portName().contains("usbmodem"))
            {
                // quick probe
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
            appendLog(logLineText(QString("[+] Puerto detectado: %1").arg(found)));
        }
        else
        {
            appendLog(logLineText("[!] No se detectó puerto /dev/cu.usbmodem*"));
        }
    }

    // Sequence editors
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

    // Start/stop
    void onStart()
    {
        QString port = portEdit->text().trimmed();
        int baud = baudEdit->text().toInt();
        QString apn = apnEdit->text().trimmed();
        QString user = userEdit->text().trimmed();
        QString pass = passEdit->text();
        bool verbose = verboseCheck->isChecked();

        if (port.isEmpty())
        {
            QMessageBox::warning(this, "Puerto faltante", "Especifica un puerto serial o usa Autodetectar.");
            return;
        }

        // Configurar el controller
        QMetaObject::invokeMethod(controller, "configure",
                                  Qt::QueuedConnection,
                                  Q_ARG(QString, port),
                                  Q_ARG(int, baud),
                                  Q_ARG(QString, apn),
                                  Q_ARG(QString, user),
                                  Q_ARG(QString, pass),
                                  Q_ARG(bool, verbose));

        startBtn->setEnabled(false);
        stopBtn->setEnabled(true);

        QMetaObject::invokeMethod(controller, "runSequence", Qt::QueuedConnection, Q_ARG(QList<CommandStep>, seq));
    }

    void onStop()
    {
        appendLog(logLineText(">> Solicitud de detención..."));
        QMetaObject::invokeMethod(controller, "stopSequence", Qt::QueuedConnection);
        startBtn->setEnabled(true);
        stopBtn->setEnabled(false);
    }

    void onFinished(bool success)
    {
        appendLog(logLineText(QString(">>> Secuencia finalizada. Éxito: %1").arg(success ? "sí" : "no")));
        startBtn->setEnabled(true);
        stopBtn->setEnabled(false);
    }

private:
    // UI elements
    QLineEdit *portEdit;
    QLineEdit *baudEdit;
    QLineEdit *apnEdit;
    QLineEdit *userEdit;
    QLineEdit *passEdit;
    QCheckBox *verboseCheck;
    QListWidget *seqList;
    QPlainTextEdit *logs;
    QPushButton *startBtn;
    QPushButton *stopBtn;

    // controller
    DUNController *controller;
    QThread *workerThread;

    // sequence store
    QList<CommandStep> seq;

    void populateDefaultSequence()
    {
        seq.clear();

        // ---------- Reset y chequeo básico ----------
        seq.append({"reset", "ATZ", "OK", false, 2000, 0, "Reset del módem"});
        seq.append({"id", "ATI", "OK", false, 2000, 0, "Identificación del módem"});
        seq.append({"reg", "AT+CREG?", "+CREG:", false, 3000, 0, "Comprobando registro de red"});

        // ---------- Estado GPRS ----------
        seq.append({"gprs_check", "AT+CGATT?", "\\+CGATT: (\\d)", true, 3000, 0,
                    "Comprobando estado GPRS", "", "GPRS_ATTACHED", "1"});

        // Si no estaba adjuntado:
        seq.append({"gprs_attach", "AT+CGATT=1", "OK", false, 3000, 0,
                    "Adjuntando a GPRS", "GPRS_ATTACHED==0", "GPRS_ATTACHED", "1"});

        seq.append({"wait_gprs", "SLEEP", "", false, 2000, 0,
                    "Esperando registro GPRS (2s)", "GPRS_ATTACHED==1"});

        // ---------- Activación PDP context ----------
        seq.append({"pdp_act", "AT+CGACT=1,1", "AT+CGACT=1,1", false, 3000, 0,
                    "Activando contexto PDP 1", "GPRS_ATTACHED==1"});

        // ---------- Configuración APN ----------
        seq.append({"set_apn", "AT+CGDCONT=1,\"IP\",\"${APN}\"", "OK|ERROR", true, 3000, 0,
                    "Configurando APN", "GPRS_ATTACHED==1"});

        // ---------- Comprobación de IP ----------
        seq.append({"ip_check", "AT+CGPADDR=1", "+CGPADDR:", false, 3000, 0,
                    "Obteniendo dirección IP asignada", "GPRS_ATTACHED==1"});

        // ---------- Marcado DUN ----------
        seq.append({"dial", "ATD*99#", "CONNECT", false, 15000, 0,
                    "Marcando *99# para conexión DUN", "GPRS_ATTACHED==1"});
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

// ------------------------ main ------------------------
int main(int argc, char *argv[])
{
    QApplication a(argc, argv);
    MainWindow w;
    w.show();
    return a.exec();
}

#include "main.moc"