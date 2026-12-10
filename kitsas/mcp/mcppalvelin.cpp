/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "mcppalvelin.h"
#include "mcptyokalu.h"
#include "mcpasetukset.h"
#include "mcpvahvistusdialogi.h"

#include "db/kirjanpito.h"
#include "db/yhteysmodel.h"
#include "versio.h"

#include <QTcpServer>
#include <QTcpSocket>
#include <QJsonDocument>
#include <QJsonArray>
#include <QTimer>
#include <QPointer>
#include <QDebug>
#include <QCryptographicHash>

McpPalvelin* McpPalvelin::instanssi__ = nullptr;

namespace {

constexpr qsizetype MAKSIMI_OTSAKKEET = 64 * 1024;
constexpr qsizetype MAKSIMI_RUNKO = 4 * 1024 * 1024;
constexpr int TYOKALUN_AIKAKATKAISU = 120000;   // vahvistusdialogi voi viedä aikaa

const QStringList TUETUT_VERSIOT = { "2025-06-18", "2025-03-26", "2024-11-05" };

const char* OHJEET =
    "Kitsas-kirjanpito-ohjelman MCP-palvelin. Työkalut käyttävät sitä kirjanpitoa, "
    "joka Kitsaksessa on parhaillaan auki (Kitsas-pilvi tai paikallinen tiedosto); "
    "jokaisen vastauksen kentässä 'kirjanpito' on sen nimi. "
    "Rahasummat ovat euroja, päivämäärät ISO-muodossa (VVVV-KK-PP). "
    "Tilikausi annetaan sen alkupäivällä tai millä tahansa kauden päivällä. "
    "Tilinumerot ovat suomalaisen tilikartan mukaisia: 1... vastaavaa, 2... vastattavaa, "
    "3... ja suuremmat tulostilejä. Aloita kutsumalla kirjanpito_tiedot. "
    "Kaikki muutokset (budjetti, erien kohdistus, tositteiden korjaus, korjaustositteet) "
    "tehdään ensin kuivaharjoituksena; näytä muutokset käyttäjälle. Varsinainen tallennus "
    "vaatii aina käyttäjän hyväksynnän Kitsaksen omassa vahvistusikkunassa. "
    "Tase-erien selvittelyyn: tase_erat ja eran_viennit; virheiden etsintään: tarkasta_kirjanpito. "
    "Liitteiden (esim. PDF-tiliote, lasku) sisällön saa työkalulla liite; tiliotteen rivit ja "
    "kohdistusehdotukset työkalulla tiliote. Uudet tositteet: tosite_lisaa; tiliotteen rivien "
    "kohdistus: tiliote_kohdista.";

bool vakioaikainenVertailu(const QByteArray& a, const QByteArray& b)
{
    // Vertaillaan tiivisteitä, jotta pituuskaan ei vuoda ajoituksesta
    const QByteArray ha = QCryptographicHash::hash(a, QCryptographicHash::Sha256);
    const QByteArray hb = QCryptographicHash::hash(b, QCryptographicHash::Sha256);
    unsigned char ero = 0;
    for(int i=0; i < ha.size(); i++)
        ero |= static_cast<unsigned char>(ha.at(i) ^ hb.at(i));
    return ero == 0;
}

QJsonObject rpcVastaus(const QJsonValue& id, const QJsonObject& tulos)
{
    return QJsonObject{ {"jsonrpc", "2.0"}, {"id", id}, {"result", tulos} };
}

QJsonObject rpcVirhe(const QJsonValue& id, int koodi, const QString& viesti)
{
    return QJsonObject{ {"jsonrpc", "2.0"}, {"id", id},
                        {"error", QJsonObject{ {"code", koodi}, {"message", viesti} }} };
}

QString kirjanpidonNimi()
{
    if( !kp()->yhteysModel())
        return QString();
    return kp()->asetukset()->nimi();
}

}

// ---------------------------------------------------------------------------

McpPalvelin *McpPalvelin::instanssi()
{
    if( !instanssi__)
        instanssi__ = new McpPalvelin(kp());
    return instanssi__;
}

McpPalvelin::McpPalvelin(QObject *parent) : QObject(parent)
{
    rekisteroiKirjanpitoTyokalut(tyokalut_);
    rekisteroiSaldoTyokalut(tyokalut_);
    rekisteroiTositeTyokalut(tyokalut_);
    rekisteroiBudjettiTyokalut(tyokalut_);
    rekisteroiEraTyokalut(tyokalut_);
    rekisteroiTarkastusTyokalut(tyokalut_);
    rekisteroiKorjausTyokalut(tyokalut_);
    rekisteroiLiiteTyokalut(tyokalut_);
    rekisteroiTilioteTyokalut(tyokalut_);
    rekisteroiLisaysTyokalut(tyokalut_);
    rekisteroiProjektiTyokalut(tyokalut_);
}

McpPalvelin::~McpPalvelin()
{
    qDeleteAll(tyokalut_);
    instanssi__ = nullptr;
}

void McpPalvelin::paivitaAsetuksista()
{
    pysayta();
    if( McpAsetukset::kaytossa())
        kaynnista();
}

bool McpPalvelin::kaynnista()
{
    if( kaynnissa())
        return true;

    virhe_.clear();
    palvelin_ = new QTcpServer(this);
    connect(palvelin_, &QTcpServer::newConnection, this, &McpPalvelin::uusiYhteys);

    if( !palvelin_->listen(QHostAddress::LocalHost, static_cast<quint16>(McpAsetukset::portti()))) {
        virhe_ = palvelin_->errorString();
        qWarning() << "MCP-palvelimen käynnistys epäonnistui:" << virhe_;
        palvelin_->deleteLater();
        palvelin_ = nullptr;
        emit tilaMuuttui();
        return false;
    }
    qInfo() << "MCP-palvelin kuuntelee osoitteessa http://127.0.0.1:" << palvelin_->serverPort() << "/mcp";
    emit tilaMuuttui();
    return true;
}

void McpPalvelin::pysayta()
{
    if( palvelin_) {
        palvelin_->close();
        palvelin_->deleteLater();
        palvelin_ = nullptr;
        emit tilaMuuttui();
    }
}

bool McpPalvelin::kaynnissa() const
{
    return palvelin_ && palvelin_->isListening();
}

int McpPalvelin::portti() const
{
    return kaynnissa() ? palvelin_->serverPort() : McpAsetukset::portti();
}

void McpPalvelin::uusiYhteys()
{
    while( palvelin_ && palvelin_->hasPendingConnections()) {
        QTcpSocket* socket = palvelin_->nextPendingConnection();
        new McpYhteys(socket, this);
    }
}

bool McpPalvelin::tyokaluNakyy(const McpTyokalu *tyokalu) const
{
    if( tyokalu->kirjoittaa() && !McpAsetukset::salliKirjoitus())
        return false;
    YhteysModel* yhteys = kp()->yhteysModel();
    if( yhteys && tyokalu->oikeus() && !yhteys->onkoOikeutta(tyokalu->oikeus()))
        return false;
    return true;
}

QJsonObject McpPalvelin::tyokaluLista() const
{
    QJsonArray lista;
    for(const McpTyokalu* tyokalu : tyokalut_) {
        if( !tyokaluNakyy(tyokalu))
            continue;
        QJsonObject skeema = tyokalu->syoteSkeema();
        if( skeema.isEmpty())
            skeema = QJsonObject{{"type","object"},{"properties",QJsonObject()}};
        QJsonObject kuvaus{
            {"name", tyokalu->nimi()},
            {"description", tyokalu->kuvaus()},
            {"inputSchema", skeema},
            {"annotations", QJsonObject{
                {"readOnlyHint", !tyokalu->kirjoittaa()},
                {"destructiveHint", false},
                {"openWorldHint", false}
            }}
        };
        lista.append(kuvaus);
    }
    return QJsonObject{{"tools", lista}};
}

QJsonObject McpPalvelin::tekstiTulos(const QString &teksti, bool virhe)
{
    return QJsonObject{
        {"content", QJsonArray{ QJsonObject{{"type","text"},{"text", teksti}} }},
        {"isError", virhe}
    };
}

void McpPalvelin::kutsuTyokalua(const QJsonObject &params, std::function<void (const QJsonObject &)> tulos)
{
    const QString nimi = params.value("name").toString();
    const QJsonObject parametrit = params.value("arguments").toObject();

    McpTyokalu* tyokalu = nullptr;
    for(McpTyokalu* t : tyokalut_)
        if( t->nimi() == nimi)
            tyokalu = t;

    if( !tyokalu || !tyokaluNakyy(tyokalu)) {
        if( tyokalu && tyokalu->kirjoittaa() && !McpAsetukset::salliKirjoitus())
            tulos(tekstiTulos(tr("Kirjoittavat työkalut on poistettu käytöstä Kitsaksen MCP-asetuksissa."), true));
        else if( tyokalu )
            tulos(tekstiTulos(tr("Käyttäjällä ei ole oikeutta tähän toimintoon tässä kirjanpidossa."), true));
        else
            tulos(tekstiTulos(tr("Tuntematon työkalu: %1").arg(nimi), true));
        return;
    }
    if( !kp()->yhteysModel()) {
        tulos(tekstiTulos(tr("Kitsaksessa ei ole avattu kirjanpitoa. Pyydä käyttäjää avaamaan kirjanpito Kitsaksessa."), true));
        return;
    }

    qInfo() << "MCP-työkalu" << nimi << QJsonDocument(parametrit).toJson(QJsonDocument::Compact);

    // Varmistetaan, että tulos palautetaan tasan kerran (myös aikakatkaisussa)
    auto palautettu = std::make_shared<bool>(false);
    QPointer<McpPalvelin> vahti(this);
    const QString kirjanpito = kirjanpidonNimi();
    const QString tyyppi = kp()->onkoPilvessa() ? QStringLiteral("pilvi") : QStringLiteral("paikallinen");

    // Aikakatkaisu. Jos käyttäjä on vahvistamassa muutosta (dialogi auki tai juuri
    // hyväksytty ja tallennus käynnissä), odotetaan: käyttäjä voi pysäyttää
    // dialogin aikarajan ja lukea muutokset rauhassa.
    QTimer* aikavahti = new QTimer(this);
    aikavahti->setSingleShot(true);
    connect(aikavahti, &QTimer::timeout, this, [aikavahti, palautettu, tulos, nimi] {
        if( *palautettu ) {
            aikavahti->deleteLater();
            return;
        }
        if( McpVahvistusDialogi::odottaaKayttajaa()) {
            aikavahti->start(5000);
            return;
        }
        *palautettu = true;
        aikavahti->deleteLater();
        tulos(tekstiTulos(tr("Työkalu %1 ei valmistunut ajoissa.").arg(nimi), true));
    });
    aikavahti->start(TYOKALUN_AIKAKATKAISU);

    tyokalu->suorita(parametrit, [palautettu, tulos, nimi, kirjanpito, tyyppi, vahti](const McpTulos& t) {
        if( *palautettu ) return;
        *palautettu = true;
        if( vahti ) emit vahti->tyokaluKutsuttu(nimi, t.onnistui());
        if( !t.onnistui()) {
            tulos(tekstiTulos(t.virhe, true));
            return;
        }
        QJsonObject runko{
            {"kirjanpito", kirjanpito},
            {"tallennus", tyyppi},
            {"tulos", t.data}
        };
        QJsonObject vastaus = tekstiTulos(QString::fromUtf8(QJsonDocument(runko).toJson(QJsonDocument::Compact)), false);
        if( !t.lisasisalto.isEmpty()) {
            QJsonArray sisalto = vastaus.value("content").toArray();
            for(const QJsonValue& lohko : t.lisasisalto)
                sisalto.append(lohko);
            vastaus.insert("content", sisalto);
        }
        vastaus.insert("structuredContent", runko);
        tulos(vastaus);
    });
}

void McpPalvelin::kasitteleRpc(const QJsonObject &viesti, std::function<void (const QJsonObject &)> vastaa)
{
    const QString metodi = viesti.value("method").toString();
    const QJsonValue id = viesti.value("id");
    const bool ilmoitus = !viesti.contains("id");

    if( viesti.value("jsonrpc").toString() != "2.0" || metodi.isEmpty()) {
        if( ilmoitus) vastaa(QJsonObject());   // vastaus/ilmoitus ilman metodia
        else vastaa(rpcVirhe(id, -32600, "Invalid Request"));
        return;
    }
    if( ilmoitus) {
        // notifications/initialized, notifications/cancelled ym. eivät vaadi vastausta
        vastaa(QJsonObject());
        return;
    }

    if( metodi == "initialize") {
        const QString pyydetty = viesti.value("params").toObject().value("protocolVersion").toString();
        const QString versio = TUETUT_VERSIOT.contains(pyydetty) ? pyydetty : TUETUT_VERSIOT.first();
        QJsonObject tulos{
            {"protocolVersion", versio},
            {"capabilities", QJsonObject{ {"tools", QJsonObject{{"listChanged", false}}} }},
            {"serverInfo", QJsonObject{ {"name","kitsas"}, {"title","Kitsas"}, {"version", KITSAS_VERSIO} }},
            {"instructions", QString::fromUtf8(OHJEET)}
        };
        vastaa(rpcVastaus(id, tulos));
    } else if( metodi == "ping") {
        vastaa(rpcVastaus(id, QJsonObject()));
    } else if( metodi == "tools/list") {
        vastaa(rpcVastaus(id, tyokaluLista()));
    } else if( metodi == "tools/call") {
        kutsuTyokalua(viesti.value("params").toObject(), [vastaa, id](const QJsonObject& tulos) {
            vastaa(rpcVastaus(id, tulos));
        });
    } else {
        vastaa(rpcVirhe(id, -32601, QString("Method not found: %1").arg(metodi)));
    }
}

// ---------------------------------------------------------------------------

McpYhteys::McpYhteys(QTcpSocket *socket, McpPalvelin *palvelin)
    : QObject(palvelin), socket_(socket), palvelin_(palvelin)
{
    socket_->setParent(this);
    connect(socket_, &QTcpSocket::readyRead, this, &McpYhteys::lue);
    connect(socket_, &QTcpSocket::disconnected, this, &QObject::deleteLater);
}

void McpYhteys::lue()
{
    puskuri_.append(socket_->readAll());
    if( !kasittelyssa_)
        kasittele();
}

void McpYhteys::kasittele()
{
    const qsizetype otsakkeidenLoppu = puskuri_.indexOf("\r\n\r\n");
    if( otsakkeidenLoppu < 0) {
        if( puskuri_.size() > MAKSIMI_OTSAKKEET) {
            suljeVastauksenJalkeen_ = true;
            vastaaVirhe(431, "Request header too large");
        }
        return;
    }

    const QList<QByteArray> rivit = puskuri_.left(otsakkeidenLoppu).split('\n');
    const QList<QByteArray> pyyntorivi = rivit.value(0).trimmed().split(' ');
    const QByteArray metodi = pyyntorivi.value(0);
    QByteArray polku = pyyntorivi.value(1);
    if( polku.contains('?'))
        polku = polku.left(polku.indexOf('?'));

    QMap<QByteArray,QByteArray> otsakkeet;
    for(int i=1; i < rivit.size(); i++) {
        const QByteArray rivi = rivit.at(i).trimmed();
        const qsizetype kaksoispiste = rivi.indexOf(':');
        if( kaksoispiste > 0)
            otsakkeet.insert(rivi.left(kaksoispiste).trimmed().toLower(), rivi.mid(kaksoispiste+1).trimmed());
    }

    bool ok = true;
    const qsizetype pituus = otsakkeet.value("content-length", "0").toLongLong(&ok);
    if( !ok || pituus < 0 || pituus > MAKSIMI_RUNKO) {
        suljeVastauksenJalkeen_ = true;
        vastaaVirhe(413, "Request body too large");
        return;
    }
    const qsizetype kokonaan = otsakkeidenLoppu + 4 + pituus;
    if( puskuri_.size() < kokonaan)
        return;     // odotetaan loppua

    const QByteArray runko = puskuri_.mid(otsakkeidenLoppu + 4, pituus);
    puskuri_.remove(0, kokonaan);
    kasittelyssa_ = true;
    suljeVastauksenJalkeen_ = otsakkeet.value("connection").toLower() == "close";

    // DNS rebinding -suoja: selaimesta tulevan pyynnön Originin on oltava paikallinen
    const QByteArray origin = otsakkeet.value("origin");
    if( !origin.isEmpty() && !origin.startsWith("http://localhost") && !origin.startsWith("http://127.0.0.1")) {
        vastaaVirhe(403, "Forbidden origin");
        return;
    }

    if( polku != "/mcp") {
        vastaaVirhe(404, "Not found");
        return;
    }
    if( metodi != "POST") {
        vastaa(405, QByteArray(), "text/plain", {{"Allow", "POST"}});
        return;
    }

    const QByteArray odotettu = "Bearer " + McpAsetukset::token().toLatin1();
    QByteArray annettu = otsakkeet.value("authorization");
    if( annettu.toLower().startsWith("bearer "))
        annettu = "Bearer " + annettu.mid(7).trimmed();
    if( !vakioaikainenVertailu(annettu, odotettu)) {
        vastaa(401, QByteArray(R"({"error":"unauthorized"})"), "application/json",
               {{"WWW-Authenticate", "Bearer realm=\"kitsas\""}});
        return;
    }

    QJsonParseError virhe;
    const QJsonDocument doc = QJsonDocument::fromJson(runko, &virhe);
    if( virhe.error != QJsonParseError::NoError || !doc.isObject()) {
        const QJsonObject vastaus{ {"jsonrpc","2.0"}, {"id", QJsonValue()},
                                   {"error", QJsonObject{{"code", doc.isArray() ? -32600 : -32700},
                                                         {"message", doc.isArray() ? "Batch requests are not supported" : "Parse error"}}} };
        vastaa(400, QJsonDocument(vastaus).toJson(QJsonDocument::Compact));
        return;
    }

    QPointer<McpYhteys> vahti(this);
    palvelin_->kasitteleRpc(doc.object(), [vahti](const QJsonObject& vastaus) {
        if( !vahti) return;     // asiakas ehti katkaista yhteyden
        if( vastaus.isEmpty())
            vahti->vastaa(202, QByteArray(), "text/plain");
        else
            vahti->vastaa(200, QJsonDocument(vastaus).toJson(QJsonDocument::Compact));
    });
}

void McpYhteys::vastaa(int status, const QByteArray &runko, const QByteArray &tyyppi,
                       const QMap<QByteArray, QByteArray> &otsakkeet)
{
    static const QMap<int,QByteArray> selitteet{
        {200,"OK"},{202,"Accepted"},{400,"Bad Request"},{401,"Unauthorized"},{403,"Forbidden"},
        {404,"Not Found"},{405,"Method Not Allowed"},{413,"Payload Too Large"},
        {431,"Request Header Fields Too Large"},{500,"Internal Server Error"} };

    QByteArray vastaus = "HTTP/1.1 " + QByteArray::number(status) + " " + selitteet.value(status, "Error") + "\r\n";
    if( !runko.isEmpty() || status == 200)
        vastaus += "Content-Type: " + tyyppi + (tyyppi.startsWith("application/json") ? "; charset=utf-8" : "") + "\r\n";
    vastaus += "Content-Length: " + QByteArray::number(runko.size()) + "\r\n";
    vastaus += "Cache-Control: no-store\r\n";
    for(auto it = otsakkeet.constBegin(); it != otsakkeet.constEnd(); ++it)
        vastaus += it.key() + ": " + it.value() + "\r\n";
    vastaus += suljeVastauksenJalkeen_ ? "Connection: close\r\n" : "Connection: keep-alive\r\n";
    vastaus += "\r\n";
    vastaus += runko;

    socket_->write(vastaus);
    socket_->flush();
    kasittelyssa_ = false;

    if( suljeVastauksenJalkeen_) {
        socket_->disconnectFromHost();
        return;
    }
    if( !puskuri_.isEmpty())
        QTimer::singleShot(0, this, &McpYhteys::kasittele);
}

void McpYhteys::vastaaVirhe(int status, const QString &viesti)
{
    vastaa(status, QJsonDocument(QJsonObject{{"error", viesti}}).toJson(QJsonDocument::Compact));
}
