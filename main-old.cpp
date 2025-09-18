/*
Single-file Qt 5.12 demo: Combined Radio Server + Client (broadcaster + listener)
Features:
 - Runs an in-process TCP server that accepts broadcasters and listeners
 - You can broadcast captured microphone audio (uncompressed 16-bit PCM) to the server
 - Other listeners (local or remote) can connect and play the stream
 - Simple metadata support: send a text string (textbox + Send) and server forwards it
 - Single-file demo. For production use you should add proper error handling, threading,
   encoding (Speex/Vorbis) and reconnection logic.

Notes about codecs: This demo streams raw PCM (uncompressed) for simplicity so it "just works"
with Qt's QAudioInput/QAudioOutput. To use Speex or Vorbis:
 - Encode microphone PCM with libspeex or libvorbis/ogg before sending (broadcaster side).
 - Send small container frames (e.g. Ogg pages or custom framing). Include mime/codec header
   in the initial handshake (e.g. `CODEC:vorbis;channels=2;rate=44100\n`).
 - On listener side decode with the matching decoder and feed decoded PCM into QAudioOutput.

Build (qmake): create a project file (radio.pro) with:
QT += widgets network multimedia
SOURCES += qt_radio_demo.cpp
Then run:
qmake radio.pro
make

Run the binary. The UI contains controls for starting the server, adding remote stations,
starting local broadcast (captures mic), listing stations, connecting to a station and
sending metadata.

This is a compact educational demo, not production-ready.
*/

#include <QtWidgets>
#include <QtNetwork>
#include <QtMultimedia>

// --- Protocol notes ---
// 1) Handshake lines are line-based ASCII ending with '\n'. The first line sent by a new
//    connection MUST be one of:
//    BROADCAST:<station_name>\n   -- this connection will be treated as a broadcaster for that station
//    LISTEN:<station_name>\n      -- this connection will be treated as a listener/subscriber
//    INFO\n -- reserved
// 2) After BROADCAST handshake the broadcaster MAY send metadata lines in the form:
//    META:<utf8 text>\n
//    For audio data, broadcaster sends frames with a 4-byte big-endian uint32 length followed
//    immediately by that many bytes of PCM data (raw 16-bit little endian samples matching
//    the agreed audio format). The server will forward metadata lines and framed audio
//    payloads to all listeners of that station.

// Utility helper
static quint32 readUInt32BE(const QByteArray &b){
    const uchar *d = reinterpret_cast<const uchar*>(b.constData());
    return (quint32(d[0])<<24) | (quint32(d[1])<<16) | (quint32(d[2])<<8) | quint32(d[3]);
}
static QByteArray uint32ToBE(quint32 v){
    QByteArray out(4, '\0');
    uchar *d = reinterpret_cast<uchar*>(out.data());
    d[0] = (v>>24)&0xff; d[1] = (v>>16)&0xff; d[2] = (v>>8)&0xff; d[3] = v&0xff;
    return out;
}

// Forward declarations
class RadioServer;
class StationEntry;

// --- RadioServer: accepts connections and routes audio+metadata ---
class RadioServer : public QTcpServer {
    Q_OBJECT
public:
    struct ClientInfo {
        QTcpSocket *sock;
        QString role; // "broadcaster" or "listener"
        QString station;
        QByteArray buffer; // incoming partial data
    };

    RadioServer(QObject *parent=nullptr) : QTcpServer(parent) {}

    bool start(quint16 port){
        if(!listen(QHostAddress::Any, port)) return false;
        qInfo() << "Server listening on port" << port;
        return true;
    }

    QList<QString> stationList() const { return stations.keys(); }

signals:
    void stationListChanged();
    void stationMetadataUpdated(const QString &station, const QString &meta);
    void stationStarted(const QString &station);
    void stationStopped(const QString &station);

protected:
    void incomingConnection(qintptr handle) override {
        QTcpSocket *s = new QTcpSocket(this);
        if(!s->setSocketDescriptor(handle)){
            delete s; return;
        }
        ClientInfo info;
        info.sock = s;
        info.role = "unknown";
        info.station = "";
        info.buffer.clear();
        clients.insert(s, info);

        connect(s, &QTcpSocket::readyRead, this, [this, s](){ this->onReadyRead(s); });
        connect(s, &QTcpSocket::disconnected, this, [this, s](){ this->onDisconnected(s); });
        qInfo() << "New incoming connection from" << s->peerAddress().toString();
    }

private slots:
    void onReadyRead(QTcpSocket *s){
        if(!clients.contains(s)) return;
        ClientInfo &ci = clients[s];
        QByteArray data = s->readAll();
        if(data.isEmpty()) return;
        ci.buffer.append(data);

        // If role unknown, parse first line
        if(ci.role == "unknown"){
            int idx = ci.buffer.indexOf('\n');
            if(idx == -1) return; // wait
            QByteArray line = ci.buffer.left(idx);
            ci.buffer.remove(0, idx+1);
            if(line.startsWith("BROADCAST:")){
                ci.role = "broadcaster";
                ci.station = QString::fromUtf8(line.mid(QString("BROADCAST:").size()));
                stations[ci.station].broadcaster = s;
                if(!stations[ci.station].hasListeners()) emit stationStarted(ci.station);
                emit stationListChanged();
                qInfo() << "Registered broadcaster for" << ci.station;
            } else if(line.startsWith("LISTEN:")){
                ci.role = "listener";
                ci.station = QString::fromUtf8(line.mid(QString("LISTEN:").size()));
                stations[ci.station].listeners.append(s);
                emit stationListChanged();
                qInfo() << "Registered listener for" << ci.station;
            } else {
                // Unknown — close
                s->write("ERROR:bad-handshake\n");
                s->disconnectFromHost();
                return;
            }
        }

        // Process buffer: broadcaster sends META lines or framed audio
        if(ci.role == "broadcaster"){
            // We will look for META:...\n sequences; else treat as framed audio where the next 4 bytes are length
            while(!ci.buffer.isEmpty()){
                // If starts with "META:" then handle that line
                if(ci.buffer.startsWith("META:")){
                    int idx = ci.buffer.indexOf('\n');
                    if(idx == -1) break; // wait for full line
                    QByteArray line = ci.buffer.left(idx);
                    ci.buffer.remove(0, idx+1);
                    QByteArray meta = line.mid(5);
                    QString metaStr = QString::fromUtf8(meta);
                    // forward to listeners
                    forwardMeta(ci.station, metaStr);
                    emit stationMetadataUpdated(ci.station, metaStr);
                    qInfo() << "META for" << ci.station << ":" << metaStr;
                    continue;
                }
                // Else we expect at least 4 bytes for length
                if(ci.buffer.size() < 4) break;
                QByteArray lenBytes = ci.buffer.left(4);
                quint32 payloadLen = readUInt32BE(lenBytes);
                if(ci.buffer.size() < int(4 + payloadLen)) break; // wait
                QByteArray payload = ci.buffer.mid(4, payloadLen);
                ci.buffer.remove(0, 4+payloadLen);
                // Forward payload to listeners
                forwardAudioFrame(ci.station, payload);
            }
        } else if(ci.role == "listener"){
            // Listeners don't send any further data in this simple protocol
            // (could implement pings/requests later)
        }
    }

    void onDisconnected(QTcpSocket *s){
        if(!clients.contains(s)) return;
        ClientInfo ci = clients.take(s);
        qInfo() << "Disconnected" << s->peerAddress().toString() << ci.role << ci.station;
        if(ci.role == "broadcaster"){
            // remove broadcaster
            if(stations.contains(ci.station)){
                if(stations[ci.station].broadcaster == s) stations[ci.station].broadcaster = nullptr;
                // tell listeners stream ended
                QByteArray endMsg = "META:__STREAM_ENDED__\n";
                for(QTcpSocket *ls : stations[ci.station].listeners){ if(ls && ls->isOpen()) ls->write(endMsg); }
                emit stationStopped(ci.station);
            }
        } else if(ci.role == "listener"){
            if(stations.contains(ci.station)){
                stations[ci.station].listeners.removeAll(s);
            }
        }
        emit stationListChanged();
        s->deleteLater();
    }

private:
    struct Station {
        QTcpSocket *broadcaster = nullptr;
        QList<QTcpSocket*> listeners;
        bool hasListeners() const { return !listeners.isEmpty(); }
    };

    QHash<QTcpSocket*, ClientInfo> clients;
    QMap<QString, Station> stations;

    void forwardMeta(const QString &station, const QString &meta){
        if(!stations.contains(station)) return;
        QByteArray line = QString("META:%1\n").arg(meta).toUtf8();
        for(QTcpSocket *ls : stations[station].listeners){ if(ls && ls->isOpen()) ls->write(line); }
    }
    void forwardAudioFrame(const QString &station, const QByteArray &frame){
        if(!stations.contains(station)) return;
        QByteArray header = uint32ToBE(frame.size());
        for(QTcpSocket *ls : stations[station].listeners){ if(ls && ls->isOpen()){
            ls->write(header);
            ls->write(frame);
        }}
    }
};

// --- Simple client/player that connects to a station and plays audio ---
class StationPlayer : public QObject {
    Q_OBJECT
public:
    StationPlayer(QObject *parent=nullptr) : QObject(parent), socket(nullptr), audioOut(nullptr), outputIODevice(nullptr){
        format.setSampleRate(44100);
        format.setChannelCount(1);
        format.setSampleSize(16);
        format.setCodec("audio/pcm");
        format.setByteOrder(QAudioFormat::LittleEndian);
        format.setSampleType(QAudioFormat::SignedInt);
    }

    ~StationPlayer(){ stop(); }

    void start(const QString &host, quint16 port, const QString &station){
        stop();
        socket = new QTcpSocket(this);
        connect(socket, &QTcpSocket::readyRead, this, &StationPlayer::onReadyRead);
        connect(socket, &QTcpSocket::disconnected, this, &StationPlayer::onDisconnected);
        socket->connectToHost(host, port);
        if(!socket->waitForConnected(3000)){
            emit errorOccurred(QString("Connect failed: %1").arg(socket->errorString()));
            socket->deleteLater(); socket = nullptr; return;
        }
        // send handshake
        QByteArray hs = QString("LISTEN:%1\n").arg(station).toUtf8();
        socket->write(hs);
        socket->flush();

        // create audio output
        audioOut = new QAudioOutput(format, this);
        outputIODevice = audioOut->start();
        buffer.clear();
        qInfo() << "Started listening to" << station << "at" << host << port;
        emit started();
    }

    void stop(){
        if(socket){ socket->disconnectFromHost(); socket->deleteLater(); socket=nullptr; }
        if(audioOut){ audioOut->stop(); audioOut->deleteLater(); audioOut=nullptr; outputIODevice=nullptr; }
    }

signals:
    void started();
    void stopped();
    void metadataReceived(const QString &meta);
    void errorOccurred(const QString &err);

private slots:
    void onReadyRead(){
        if(!socket) return;
        buffer.append(socket->readAll());
        // Parse: metadata lines (META:..\n) or framed audio (4-byte length + payload)
        while(!buffer.isEmpty()){
            if(buffer.startsWith("META:")){
                int idx = buffer.indexOf('\n');
                if(idx == -1) break;
                QByteArray line = buffer.left(idx);
                buffer.remove(0, idx+1);
                QString meta = QString::fromUtf8(line.mid(5));
                emit metadataReceived(meta);
                continue;
            }
            if(buffer.size() < 4) break;
            quint32 payloadLen = readUInt32BE(buffer.left(4));
            if(buffer.size() < int(4+payloadLen)) break;
            QByteArray payload = buffer.mid(4, payloadLen);
            buffer.remove(0, 4+payloadLen);
            // write raw PCM into audio device
            if(outputIODevice)
                outputIODevice->write(payload);
        }
    }
    void onDisconnected(){ emit stopped(); }

private:
    QTcpSocket *socket;
    QAudioFormat format;
    QAudioOutput *audioOut;
    QIODevice *outputIODevice;
    QByteArray buffer;
};

// --- Broadcaster: captures from microphone and sends to server ---
class Broadcaster : public QObject {
    Q_OBJECT
public:
    Broadcaster(QObject *parent=nullptr) : QObject(parent), socket(nullptr), audioIn(nullptr), audioDevice(nullptr) {
        format.setSampleRate(44100);
        format.setChannelCount(1);
        format.setSampleSize(16);
        format.setCodec("audio/pcm");
        format.setByteOrder(QAudioFormat::LittleEndian);
        format.setSampleType(QAudioFormat::SignedInt);
    }

    ~Broadcaster(){ stop(); }
    bool isRunning() const { return socket && socket->state() == QAbstractSocket::ConnectedState; }

    void start(const QString &host, quint16 port, const QString &station){
        stop();
        socket = new QTcpSocket(this);
        socket->connectToHost(host, port);
        if(!socket->waitForConnected(3000)){
            emit errorOccurred(QString("Connect failed: %1").arg(socket->errorString()));
            socket->deleteLater(); socket=nullptr; return;
        }
        // handshake
        socket->write(QString("BROADCAST:%1\n").arg(station).toUtf8());
        socket->flush();

        QAudioDeviceInfo info = QAudioDeviceInfo::defaultInputDevice();
        if(!info.isFormatSupported(format)){
            format = info.nearestFormat(format);
        }
        audioIn = new QAudioInput(format, this);
        audioDevice = audioIn->start();
        connect(audioDevice, &QIODevice::readyRead, this, &Broadcaster::onAudioReady);
        qInfo() << "Started broadcasting" << station << "to" << host << port;
        emit started();
    }

    void stop(){
        if(audioIn){ audioIn->stop(); audioIn->deleteLater(); audioIn=nullptr; audioDevice=nullptr; }
        if(socket){ socket->disconnectFromHost(); socket->deleteLater(); socket=nullptr; }
    }

    void sendMetadata(const QString &meta){ if(socket && socket->isOpen()){ socket->write(QString("META:%1\n").arg(meta).toUtf8()); socket->flush(); } }

signals:
    void started();
    void stopped();
    void errorOccurred(const QString &err);

private slots:
    void onAudioReady(){
        if(!audioDevice || !socket) return;
        QByteArray chunk = audioDevice->readAll();
        if(chunk.isEmpty()) return;
        // For demo we send raw PCM frames with length prefix
        QByteArray header = uint32ToBE(chunk.size());
        socket->write(header);
        socket->write(chunk);
        socket->flush();
    }

private:
    QTcpSocket *socket;
    QAudioFormat format;
    QAudioInput *audioIn;
    QIODevice *audioDevice;
};

// --- MainWindow UI ---
class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow(){
        server = new RadioServer(this);
        broadcaster = new Broadcaster(this);
        player = new StationPlayer(this);

        setupUi();
        connectSignals();

        portSpin->setValue(9999);
    }

private:
    // objects
    RadioServer *server;
    Broadcaster *broadcaster;
    StationPlayer *player;

    // UI
    QWidget *central;
    QLineEdit *hostEdit;
    QSpinBox *portSpin;
    QPushButton *startServerBtn;

    QGroupBox *broadcastBox;
    QLineEdit *stationNameEdit;
    QPushButton *startBroadcastBtn;
    QPushButton *sendMetaBtn;
    QLineEdit *metaEdit;

    QGroupBox *stationsBox;
    QListWidget *stationListWidget;
    QPushButton *refreshStationsBtn;
    QPushButton *listenBtn;
    QPushButton *stopListenBtn;

    QTextEdit *logView;

    void setupUi(){
        central = new QWidget;
        setCentralWidget(central);
        auto *layout = new QHBoxLayout(central);

        // left column: server controls + broadcast
        auto *left = new QVBoxLayout;
        auto *serverGrp = new QGroupBox("Server");
        auto *srvLayout = new QGridLayout;
        srvLayout->addWidget(new QLabel("Host:"), 0, 0);
        hostEdit = new QLineEdit("127.0.0.1"); srvLayout->addWidget(hostEdit, 0, 1);
        srvLayout->addWidget(new QLabel("Port:"), 1, 0);
        portSpin = new QSpinBox; portSpin->setRange(1, 65535); srvLayout->addWidget(portSpin, 1, 1);
        startServerBtn = new QPushButton("Start Server"); srvLayout->addWidget(startServerBtn, 2, 0, 1, 2);
        serverGrp->setLayout(srvLayout);
        left->addWidget(serverGrp);

        broadcastBox = new QGroupBox("Broadcaster (mic -> server)");
        auto *bLayout = new QGridLayout;
        bLayout->addWidget(new QLabel("Station name:"), 0, 0);
        stationNameEdit = new QLineEdit("MyStation"); bLayout->addWidget(stationNameEdit, 0, 1);
        startBroadcastBtn = new QPushButton("Start Broadcasting"); bLayout->addWidget(startBroadcastBtn, 1, 0, 1, 2);
        bLayout->addWidget(new QLabel("Metadata:"), 2, 0);
        metaEdit = new QLineEdit; bLayout->addWidget(metaEdit, 2, 1);
        sendMetaBtn = new QPushButton("Send Metadata"); bLayout->addWidget(sendMetaBtn, 3, 0, 1, 2);
        broadcastBox->setLayout(bLayout);
        left->addWidget(broadcastBox);

        left->addStretch();
        layout->addLayout(left, 0);

        // right column: stations and log
        auto *right = new QVBoxLayout;
        stationsBox = new QGroupBox("Stations");
        auto *stLayout = new QVBoxLayout;
        stationListWidget = new QListWidget; stLayout->addWidget(stationListWidget);
        auto *btnRow = new QHBoxLayout; refreshStationsBtn = new QPushButton("Refresh"); btnRow->addWidget(refreshStationsBtn);
        listenBtn = new QPushButton("Listen"); btnRow->addWidget(listenBtn); stopListenBtn = new QPushButton("Stop"); btnRow->addWidget(stopListenBtn);
        stLayout->addLayout(btnRow);
        stationsBox->setLayout(stLayout);
        right->addWidget(stationsBox);

        logView = new QTextEdit; logView->setReadOnly(true); right->addWidget(logView, 1);

        layout->addLayout(right, 1);

        setWindowTitle("Qt Radio Server+Client Demo");
        resize(900, 600);
    }

    void connectSignals(){
        connect(startServerBtn, &QPushButton::clicked, this, &MainWindow::onStartServer);
        connect(refreshStationsBtn, &QPushButton::clicked, this, &MainWindow::onRefreshStations);
        connect(listenBtn, &QPushButton::clicked, this, &MainWindow::onListen);
        connect(stopListenBtn, &QPushButton::clicked, this, &MainWindow::onStopListen);
        connect(startBroadcastBtn, &QPushButton::clicked, this, &MainWindow::onStartBroadcast);
        connect(sendMetaBtn, &QPushButton::clicked, this, &MainWindow::onSendMeta);

        connect(server, &RadioServer::stationListChanged, this, &MainWindow::onRefreshStations);
        connect(server, &RadioServer::stationMetadataUpdated, this, &MainWindow::onStationMeta);
        connect(server, &RadioServer::stationStarted, this, &MainWindow::onStationStarted);
        connect(server, &RadioServer::stationStopped, this, &MainWindow::onStationStopped);

        connect(player, &StationPlayer::metadataReceived, this, &MainWindow::onPlayerMeta);
        connect(player, &StationPlayer::errorOccurred, this, &MainWindow::onPlayerError);
        connect(broadcaster, &Broadcaster::errorOccurred, this, &MainWindow::onBroadcasterError);
    }

private slots:
    void onStartServer(){
        quint16 port = quint16(portSpin->value());
        if(server->isListening()){
            server->close();
            startServerBtn->setText("Start Server");
            log("Server stopped");
            return;
        }
        if(server->start(port)){
            startServerBtn->setText("Stop Server");
            log(QString("Server started on port %1").arg(port));
            onRefreshStations();
        } else {
            QMessageBox::critical(this, "Error", "Could not start server");
        }
    }

    void onRefreshStations(){
        stationListWidget->clear();
        auto names = server->stationList();
        for(const QString &s : names){
            QListWidgetItem *it = new QListWidgetItem(s);
            stationListWidget->addItem(it);
        }
    }

    void onListen(){
        QString targetHost = hostEdit->text();
        quint16 port = quint16(portSpin->value());
        QListWidgetItem *it = stationListWidget->currentItem();
        if(!it){ QMessageBox::information(this, "Select", "Pick station from list"); return; }
        QString station = it->text();
        player->start(targetHost, port, station);
        log(QString("Listening to %1@%2:%3").arg(station).arg(targetHost).arg(port));
    }
    void onStopListen(){ player->stop(); log("Stopped listening"); }

    void onStartBroadcast(){
        if(broadcaster->isRunning()){
            broadcaster->stop();
            startBroadcastBtn->setText("Start Broadcasting");
            log("Stopped broadcasting");
            return;
        }
        QString targetHost = hostEdit->text();
        quint16 port = quint16(portSpin->value());
        QString station = stationNameEdit->text().trimmed();
        if(station.isEmpty()){ QMessageBox::information(this, "Station name", "Enter a station name"); return; }
        broadcaster->start(targetHost, port, station);
        startBroadcastBtn->setText("Stop Broadcasting");
        log(QString("Broadcasting %1 -> %2:%3").arg(station).arg(targetHost).arg(port));
    }

    void onSendMeta(){ QString txt = metaEdit->text(); if(txt.isEmpty()) return; broadcaster->sendMetadata(txt); log(QString("Sent metadata: %1").arg(txt)); }

    void onStationMeta(const QString &station, const QString &meta){ log(QString("Meta(%1): %2").arg(station).arg(meta)); }
    void onPlayerMeta(const QString &meta){ log(QString("Received metadata: %1").arg(meta)); }
    void onPlayerError(const QString &e){ log(QString("Player error: %1").arg(e)); }
    void onBroadcasterError(const QString &e){ log(QString("Broadcaster error: %1").arg(e)); }
    void onStationStarted(const QString &station){ log(QString("Station started: %1").arg(station)); onRefreshStations(); }
    void onStationStopped(const QString &station){ log(QString("Station stopped: %1").arg(station)); onRefreshStations(); }

    void log(const QString &s){ logView->append(QString("[%1] %2").arg(QTime::currentTime().toString()).arg(s)); }
};

int main(int argc, char **argv){
    QApplication app(argc, argv);
    MainWindow w; w.show();
    return app.exec();
}

#include "main.moc"
