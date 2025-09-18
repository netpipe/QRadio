#include <QtWidgets>
#include <QtNetwork>
#include <QtMultimedia>
#include <opus/opus.h>

// Utility helpers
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

// --- RadioServer ---
class RadioServer : public QTcpServer {
    Q_OBJECT
public:
    struct ClientInfo {
        QTcpSocket *sock;
        QString role;
        QString station;
        QByteArray buffer;
    };

    RadioServer(QObject *parent=nullptr) : QTcpServer(parent) {}

    bool start(quint16 port){
        if(!listen(QHostAddress::Any, port)) return false;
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
        ClientInfo ci; ci.sock=s; ci.role="unknown"; ci.buffer.clear();
        clients.insert(s, ci);
        connect(s,&QTcpSocket::readyRead,this,[this,s](){onReadyRead(s);});
        connect(s,&QTcpSocket::disconnected,this,[this,s](){onDisconnected(s);});
    }

private slots:
    void onReadyRead(QTcpSocket *s){
        if(!clients.contains(s)) return;
        ClientInfo &ci = clients[s];
        ci.buffer.append(s->readAll());
        if(ci.role=="unknown"){
            int idx=ci.buffer.indexOf('\n'); if(idx==-1) return;
            QByteArray line=ci.buffer.left(idx); ci.buffer.remove(0,idx+1);
            if(line.startsWith("BROADCAST:")){
                ci.role="broadcaster"; ci.station=QString::fromUtf8(line.mid(10));
                stations[ci.station].broadcaster=s;
                emit stationStarted(ci.station);
                emit stationListChanged();
            } else if(line.startsWith("LISTEN:")){
                ci.role="listener"; ci.station=QString::fromUtf8(line.mid(7));
                stations[ci.station].listeners.append(s);
                emit stationListChanged();
            } else { s->disconnectFromHost(); return; }
        }

        if(ci.role=="broadcaster"){
            while(!ci.buffer.isEmpty()){
                if(ci.buffer.startsWith("META:")){
                    int idx=ci.buffer.indexOf('\n'); if(idx==-1) break;
                    QByteArray line=ci.buffer.left(idx); ci.buffer.remove(0,idx+1);
                    QString meta=QString::fromUtf8(line.mid(5));
                    forwardMeta(ci.station, meta);
                    emit stationMetadataUpdated(ci.station,meta);
                    continue;
                }
                if(ci.buffer.size()<4) break;
                quint32 len=readUInt32BE(ci.buffer.left(4));
                if(ci.buffer.size()<int(4+len)) break;
                QByteArray payload=ci.buffer.mid(4,len);
                ci.buffer.remove(0,4+len);
                forwardAudioFrame(ci.station,payload);
            }
        }
    }

    void onDisconnected(QTcpSocket *s){
        if(!clients.contains(s)) return;
        ClientInfo ci=clients.take(s);
        if(ci.role=="broadcaster"){
            if(stations[ci.station].broadcaster==s) stations[ci.station].broadcaster=nullptr;
            emit stationStopped(ci.station);
        } else if(ci.role=="listener"){
            stations[ci.station].listeners.removeAll(s);
        }
        s->deleteLater();
        emit stationListChanged();
    }

private:
    struct Station{ QTcpSocket* broadcaster=nullptr; QList<QTcpSocket*> listeners; };
    QHash<QTcpSocket*,ClientInfo> clients;
    QMap<QString,Station> stations;
    void forwardMeta(const QString &st,const QString &m){
        QByteArray line=QString("META:%1\n").arg(m).toUtf8();
        for(QTcpSocket*ls:stations[st].listeners){ if(ls) ls->write(line);} }
    void forwardAudioFrame(const QString &st,const QByteArray &f){
        QByteArray h=uint32ToBE(f.size());
        for(QTcpSocket*ls:stations[st].listeners){ if(ls){ ls->write(h); ls->write(f);} }};
};

// --- StationPlayer with Opus decode ---
class StationPlayer: public QObject{
    Q_OBJECT
public:
    StationPlayer(QObject*parent=nullptr):QObject(parent),socket(nullptr),audioOut(nullptr),outputIODevice(nullptr){
        format.setSampleRate(48000); format.setChannelCount(1); format.setSampleSize(16);
        format.setCodec("audio/pcm"); format.setByteOrder(QAudioFormat::LittleEndian);
        format.setSampleType(QAudioFormat::SignedInt);
        int err;
        decoder = opus_decoder_create(48000, 1, &err);
        if (err != OPUS_OK || !decoder) {
            qWarning() << "Failed to init Opus decoder:" << err;
            decoder = nullptr;
        }
    }
    ~StationPlayer(){ stop(); if(decoder) opus_decoder_destroy(decoder); }
    void start(const QString &host,quint16 port,const QString &station){
        stop(); socket=new QTcpSocket(this);
        connect(socket,&QTcpSocket::readyRead,this,&StationPlayer::onReadyRead);
        socket->connectToHost(host,port);
        if(!socket->waitForConnected(3000)) return;
        socket->write(QString("LISTEN:%1\n").arg(station).toUtf8());
        audioOut=new QAudioOutput(format,this); outputIODevice=audioOut->start(); buffer.clear();
    }
    void stop(){
        if(socket){ socket->disconnectFromHost(); socket->deleteLater(); socket=nullptr; }
        if(audioOut){ audioOut->stop(); audioOut->deleteLater(); audioOut=nullptr; outputIODevice=nullptr; }
    }
signals: void metadataReceived(const QString&);
private slots:
    void onReadyRead(){
        buffer.append(socket->readAll());
        while(!buffer.isEmpty()){
            if(buffer.startsWith("META:")){
                int idx=buffer.indexOf('\n'); if(idx==-1) break;
                QByteArray line=buffer.left(idx); buffer.remove(0,idx+1);
                emit metadataReceived(QString::fromUtf8(line.mid(5))); continue;
            }
            if(buffer.size()<4) break;
            quint32 len=readUInt32BE(buffer.left(4));
            if(buffer.size()<int(4+len)) break;
            QByteArray payload=buffer.mid(4,len); buffer.remove(0,4+len);
            opus_int16 pcm[4096];
            int frameSize=opus_decode(decoder,(const unsigned char*)payload.constData(),payload.size(),pcm,4096,0);
            if(frameSize>0 && outputIODevice) outputIODevice->write((char*)pcm,frameSize*sizeof(opus_int16));
        }
    }
private:
    QTcpSocket*socket; QAudioFormat format; QAudioOutput*audioOut; QIODevice*outputIODevice; QByteArray buffer; OpusDecoder*decoder;
};

// --- Broadcaster with Opus encode ---
class Broadcaster: public QObject{
    Q_OBJECT
public:
    Broadcaster(QObject*parent=nullptr):QObject(parent),socket(nullptr),audioIn(nullptr),audioDevice(nullptr){
        format.setSampleRate(48000); format.setChannelCount(1); format.setSampleSize(16);
        format.setCodec("audio/pcm"); format.setByteOrder(QAudioFormat::LittleEndian);
        format.setSampleType(QAudioFormat::SignedInt);
        // In Broadcaster constructor
        int err;
        encoder = opus_encoder_create(48000, 1, OPUS_APPLICATION_AUDIO, &err);
        if (err != OPUS_OK || !encoder) {
            qWarning() << "Failed to init Opus encoder:" << err;
            encoder = nullptr;
        }

       opus_encoder_ctl(encoder,OPUS_SET_BITRATE(64000));
    }
    ~Broadcaster(){ stop(); if(encoder) opus_encoder_destroy(encoder); }
    bool isRunning() const { return socket && socket->state()==QAbstractSocket::ConnectedState; }
    void start(const QString &host,quint16 port,const QString &station){
        stop(); socket=new QTcpSocket(this); socket->connectToHost(host,port);
        if(!socket->waitForConnected(3000)) return;
        socket->write(QString("BROADCAST:%1\n").arg(station).toUtf8());
        QAudioDeviceInfo info=QAudioDeviceInfo::defaultInputDevice();
        if(!info.isFormatSupported(format)) format=info.nearestFormat(format);
        audioIn=new QAudioInput(format,this); audioDevice=audioIn->start();
        connect(audioDevice,&QIODevice::readyRead,this,&Broadcaster::onAudioReady);
    }
    void stop(){
        if(audioIn){ audioIn->stop(); audioIn->deleteLater(); audioIn=nullptr; audioDevice=nullptr; }
        if(socket){ socket->disconnectFromHost(); socket->deleteLater(); socket=nullptr; }
    }
    void sendMetadata(const QString &m){ if(socket) socket->write(QString("META:%1\n").arg(m).toUtf8()); }
private slots:
    void onAudioReady(){
        QByteArray chunk=audioDevice->readAll(); if(chunk.isEmpty()) return;
        const opus_int16*pcm=(const opus_int16*)chunk.constData();
        int frameSize=chunk.size()/sizeof(opus_int16);
        unsigned char data[4000];
        int nbytes=opus_encode(encoder,pcm,frameSize,data,sizeof(data));
        if(nbytes>0){ QByteArray header=uint32ToBE(nbytes); socket->write(header); socket->write((char*)data,nbytes); }
    }
private:
    QTcpSocket*socket; QAudioFormat format; QAudioInput*audioIn; QIODevice*audioDevice; OpusEncoder*encoder;
};

// --- MainWindow ---
class MainWindow: public QMainWindow{
    Q_OBJECT
public:
    MainWindow(){
        QWidget*central=new QWidget; QVBoxLayout*lay=new QVBoxLayout;
        server=new RadioServer(this);
        broadcaster=new Broadcaster(this);
        player=new StationPlayer(this);

        hostEdit=new QLineEdit("127.0.0.1"); portEdit=new QLineEdit("9999");
        QPushButton*startServerBtn=new QPushButton("Start Server");
        startBroadcastBtn=new QPushButton("Start Broadcasting");
        QPushButton*listenBtn=new QPushButton("Listen");
        stationBox=new QComboBox; metaEdit=new QLineEdit; QPushButton*sendMetaBtn=new QPushButton("Send Meta");
        logBox=new QTextEdit; logBox->setReadOnly(true);

        QFormLayout*fl=new QFormLayout; fl->addRow("Host:",hostEdit); fl->addRow("Port:",portEdit);
        lay->addLayout(fl);
        lay->addWidget(startServerBtn);
        lay->addWidget(startBroadcastBtn);
        lay->addWidget(stationBox);
        lay->addWidget(listenBtn);
        QHBoxLayout*hl=new QHBoxLayout; hl->addWidget(metaEdit); hl->addWidget(sendMetaBtn); lay->addLayout(hl);
        lay->addWidget(logBox);
        central->setLayout(lay); setCentralWidget(central);

        connect(startServerBtn,&QPushButton::clicked,this,&MainWindow::onStartServer);
        connect(startBroadcastBtn,&QPushButton::clicked,this,&MainWindow::onStartBroadcast);
        connect(listenBtn,&QPushButton::clicked,this,&MainWindow::onListen);
        connect(sendMetaBtn,&QPushButton::clicked,this,&MainWindow::onSendMeta);

        connect(server,&RadioServer::stationListChanged,this,&MainWindow::updateStations);
        connect(server,&RadioServer::stationMetadataUpdated,this,[this](const QString&st,const QString&m){ log(QString("Meta[%1]: %2").arg(st,m)); });
        connect(player,&StationPlayer::metadataReceived,this,[this](const QString&m){ log(QString("Meta: %1").arg(m)); });
    }
private slots:
    void onStartServer(){ quint16 port=portEdit->text().toUShort(); if(server->start(port)) log("Server started"); else log("Server failed"); }
    void onStartBroadcast(){ if(broadcaster->isRunning()){ broadcaster->stop(); startBroadcastBtn->setText("Start Broadcasting"); log("Stopped broadcasting"); return; } QString host=hostEdit->text(); quint16 port=portEdit->text().toUShort(); QString station="Station"+QString::number(QDateTime::currentMSecsSinceEpoch()%1000); broadcaster->start(host,port,station); startBroadcastBtn->setText("Stop Broadcasting"); log(QString("Broadcasting as %1").arg(station)); }
    void onListen(){ QString st=stationBox->currentText(); if(st.isEmpty()) return; player->start(hostEdit->text(),portEdit->text().toUShort(),st); log(QString("Listening to %1").arg(st)); }
    void onSendMeta(){ broadcaster->sendMetadata(metaEdit->text()); }
    void updateStations(){ stationBox->clear(); stationBox->addItems(server->stationList()); }
    void log(const QString &m){ logBox->append(m); }
private:
    RadioServer*server; Broadcaster*broadcaster; StationPlayer*player; QLineEdit*hostEdit,*portEdit,*metaEdit; QPushButton*startBroadcastBtn; QComboBox*stationBox; QTextEdit*logBox; };

int main(int argc,char**argv){ QApplication app(argc,argv); MainWindow w; w.show(); return app.exec(); }

#include "main.moc"
