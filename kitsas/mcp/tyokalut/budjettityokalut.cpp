/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Budjettityökalut:
 *   budjetti           GET /budjetti/{alkaa}[?kohdennukset | ?kohdennus=N]
 *   budjettivertailu   budjetti + GET /saldot?alkupvm&pvm&tuloslaskelma[&kohdennus=N]
 *   budjetti_pohja     ehdotus edellisen kauden budjetista tai toteumasta (ei kirjoita)
 *   budjetti_kirjoita  PUT /budjetti/{alkaa} (kuivaharjoitus, vahvistus, varmuuskopio)
 *
 * Reittien muodot (ks. sqlite/routes/budjettiroute.cpp):
 *   GET  /budjetti/{alkaa}                 -> { "tili": euro }   (kaikki kohdennukset summattuna)
 *   GET  /budjetti/{alkaa}?kohdennukset    -> { "kohdennusId": { "tili": euro } }
 *   GET  /budjetti/{alkaa}?kohdennus=N     -> { "tili": euro }   (N ja sen alikohdennukset)
 *   PUT  /budjetti/{alkaa}  data { "kohdennusId": { "tili": euro } }  KORVAA koko kauden budjetin
 *
 * ETUMERKIT: budjetti tallennetaan samalla etumerkillä kuin /saldot antaa tuloslaskelman
 * tilit (kredit - debet): tulot positiivisina, menot negatiivisina. Kitsaksen budjetti-ikkuna
 * näyttää kaikkien rivien summan "budjetoituna tuloksena" (arkisto/budjettimodel.cpp), ja
 * budjettivertailuraportti (raportti/laatijat/laatijantasetulos.cpp) vertaa budjettia
 * suoraan toteumaan: ero = toteutunut - budjetti, toteuma-% = toteutunut / budjetti.
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"
#include "mcp/mcpasetukset.h"
#include "mcp/budjettimuutos.h"
#include "mcp/mcpvahvistusdialogi.h"

#include "db/kirjanpito.h"
#include "db/tilikausimodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tilityyppimodel.h"
#include "db/kohdennusmodel.h"
#include "db/kohdennus.h"
#include "db/yhteysmodel.h"

#include <algorithm>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QVariantMap>
#include <QVariantList>
#include <cmath>
#include <memory>

namespace {

// ---------------------------------------------------------------------------
// Apufunktiot
// ---------------------------------------------------------------------------

/** MCP-palvelimen aikaraja työkalulle (mcppalvelin.cpp: TYOKALUN_AIKAKATKAISU) */
constexpr qint64 PALVELIMEN_AIKARAJA_MS = 120000;
/** Tämän jälkeen PUTia ei enää aloiteta, jotta vastaus ehtii asiakkaalle */
constexpr qint64 VIIMEINEN_KIRJOITUSHETKI_MS = 105000;

const char* ETUMERKKI_OHJE =
    "Etumerkit: tulot positiivisina, menot negatiivisina (kuten tuloslaskelman saldot). "
    "Tulos = kaikkien rivien summa.";

/** Varmistaa, että valmis-funktiota kutsutaan tasan kerran */
McpValmis kerran(McpValmis valmis)
{
    auto kutsuttu = std::make_shared<bool>(false);
    return [kutsuttu, valmis](const McpTulos& tulos) {
        if( *kutsuttu)
            return;
        *kutsuttu = true;
        valmis(tulos);
    };
}

bool kirjanpitoAuki()
{
    return kp() && kp()->yhteysModel();
}

QString eiKirjanpitoa()
{
    return QObject::tr("Kitsaksessa ei ole avattu kirjanpitoa. Avaa kirjanpito Kitsaksessa ja yritä uudelleen.");
}

bool annettu(const QJsonObject& parametrit, const QString& avain)
{
    const QJsonValue arvo = parametrit.value(avain);
    if( arvo.isUndefined() || arvo.isNull())
        return false;
    if( arvo.isString() && arvo.toString().trimmed().isEmpty())
        return false;
    return true;
}

/** Totuusarvo parametrista (bool, luku tai merkkijono) */
bool totuus(const QJsonObject& parametrit, const QString& avain, bool oletus)
{
    const QJsonValue arvo = parametrit.value(avain);
    if( arvo.isBool())
        return arvo.toBool();
    if( arvo.isDouble())
        return arvo.toDouble() != 0.0;
    if( arvo.isString()) {
        const QString s = arvo.toString().trimmed().toLower();
        if( s == "true" || s == "1" || s == "kylla" || s == QString::fromUtf8("kyllä") || s == "on")
            return true;
        if( s == "false" || s == "0" || s == "ei" || s == "off")
            return false;
    }
    return oletus;
}

/** Desimaaliluku parametrista */
bool desimaali(const QJsonObject& parametrit, const QString& avain, double oletus, double& arvo)
{
    arvo = oletus;
    if( !annettu(parametrit, avain))
        return true;
    const QJsonValue v = parametrit.value(avain);
    bool ok = v.isDouble();
    if( ok)
        arvo = v.toDouble();
    else if( v.isString())
        arvo = v.toString().trimmed().replace(',', '.').toDouble(&ok);
    return ok && std::isfinite(arvo);
}

/**
 * Valinnainen kohdennusparametri: id (luku tai numeerinen merkkijono) tai kohdennuksen nimi.
 * Puuttuva -> onAnnettu = false.
 */
bool kohdennusParametri(const QJsonObject& parametrit, const QString& avain,
                        int& kohdennus, bool& onAnnettu, QString& virhe)
{
    onAnnettu = annettu(parametrit, avain);
    kohdennus = 0;
    if( !onAnnettu)
        return true;

    const QJsonValue arvo = parametrit.value(avain);
    bool ok = false;
    if( arvo.isDouble()) {
        const double d = arvo.toDouble();
        ok = d == std::floor(d) && d >= 0 && d < 2.0e9;
        kohdennus = static_cast<int>(d);
    } else if( arvo.isString()) {
        kohdennus = arvo.toString().trimmed().toInt(&ok);
        if( !ok) {
            const Kohdennus nimella = kp()->kohdennukset()->kohdennus(arvo.toString().trimmed());
            if( nimella.nimi().compare(arvo.toString().trimmed(), Qt::CaseInsensitive) == 0) {
                kohdennus = nimella.id();
                ok = true;
            }
        }
    }
    if( !ok || kohdennus < 0) {
        virhe = QObject::tr("Parametri %1 on virheellinen. Anna kohdennuksen id (luku); kohdennukset saat työkalulla kohdennukset.").arg(avain);
        return false;
    }
    const BudjettiMuutos::KohdennusTieto tieto = BudjettiMuutos::kirjanpidonKohdennukset()(kohdennus);
    if( !tieto.loytyy) {
        virhe = QObject::tr("Kohdennusta %1 ei ole. Kohdennukset saat työkalulla kohdennukset.").arg(kohdennus);
        return false;
    }
    return true;
}

QString budjettiPolku(const Tilikausi& kausi)
{
    return QStringLiteral("/budjetti/%1").arg(kausi.alkaa().toString(Qt::ISODate));
}

QString lajiTekstina(const BudjettiMuutos::TiliTieto& tieto)
{
    if( tieto.tulo) return QStringLiteral("tulo");
    if( tieto.meno) return QStringLiteral("meno");
    return QStringLiteral("muu");
}

void lisaaSummaan(BudjettiMuutos::Summat& summat, const BudjettiMuutos::TiliTieto& tieto, qlonglong sentit)
{
    if( tieto.tulo)
        summat.tulot += sentit;
    else if( tieto.meno)
        summat.menot += sentit;
    else
        summat.muut += sentit;
}

/** Litteä {tili: euro} -vastaus sentteinä, nollat pois */
QMap<int, qlonglong> tilisummat(const QVariant& vastaus)
{
    QMap<int, qlonglong> tulos;
    const QVariantMap map = vastaus.toMap();
    for(auto it = map.constBegin(); it != map.constEnd(); ++it) {
        bool ok = false;
        const int tili = it.key().toInt(&ok);
        qlonglong sentit = 0;
        if( !ok || !BudjettiMuutos::euroSenteiksi(it.value(), sentit) || sentit == 0)
            continue;
        tulos.insert(tili, sentit);
    }
    return tulos;
}

QJsonValue prosentti(qlonglong osoittaja, qlonglong nimittaja)
{
    if( nimittaja == 0)
        return QJsonValue(QJsonValue::Null);
    return std::round(1000.0 * osoittaja / nimittaja) / 10.0;
}

QJsonObject kohdennusJson(int id)
{
    return QJsonObject{ {"id", id}, {"nimi", McpApu::kohdennuksenNimi(id)} };
}

/** Kuuluuko kohdennus annettuun kohdennukseen (sama tai sen alikohdennus) */
bool kuuluuKohdennukseen(int kohdennus, int ylempi)
{
    if( kohdennus == ylempi)
        return true;
    return kp()->kohdennukset()->kohdennus(kohdennus).kuuluu() == ylempi && ylempi != 0;
}

QString siistiNimi(const QString& nimi)
{
    static const QRegularExpression kielletyt(QStringLiteral("[^\\w\\-]+"),
                                              QRegularExpression::UseUnicodePropertiesOption);
    QString siisti = nimi.trimmed();
    siisti.replace(kielletyt, QStringLiteral("_"));
    while( siisti.startsWith('_') || siisti.startsWith('.')) siisti.remove(0, 1);
    while( siisti.endsWith('_') || siisti.endsWith('.')) siisti.chop(1);
    siisti = siisti.left(64);
    return siisti.isEmpty() ? QStringLiteral("kirjanpito") : siisti;
}

// ---------------------------------------------------------------------------
// budjetti
// ---------------------------------------------------------------------------

class BudjettiTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("budjetti"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Palauttaa tilikauden budjetin tileittäin. Budjetti on aina koko tilikaudelle (ei kuukausittain). "
            "ETUMERKIT: tulot ovat budjetissa positiivisia ja menot negatiivisia, samoin kuin tuloslaskelman "
            "saldoissa; budjetoitu tulos on kaikkien rivien summa. "
            "Ilman parametreja palautetaan kaikkien kohdennusten summa tileittäin. "
            "kohdennus = vain tämä kohdennus ja sen alikohdennukset (projektit). "
            "erittely = true palauttaa rivit kohdennuksittain (kohdennus 0 = Yleinen) – käytä tätä, "
            "kun aiot muokata budjettia budjetti_kirjoita-työkalulla, koska budjetti tallennetaan kohdennuksittain.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"({
            "type": "object",
            "properties": {
                "tilikausi": {"type": "string", "description": "Tilikauden alkupäivä VVVV-KK-PP, mikä tahansa kauden päivä tai vuosi VVVV. Oletus: nykyinen tilikausi."},
                "kohdennus": {"type": ["integer", "string"], "description": "Valinnainen kohdennuksen id (tai nimi). Rajaa tähän kohdennukseen ja sen alikohdennuksiin."},
                "erittely": {"type": "boolean", "default": false, "description": "true = rivit kohdennuksittain {tili, kohdennus, euro}."}
            }
        })");
    }

    qlonglong oikeus() const override { return YhteysModel::BUDJETTI; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        McpValmis valmis = kerran(valmisFunktio);
        if( !kirjanpitoAuki()) { valmis(McpTulos::epaonnistui(eiKirjanpitoa())); return; }

        Tilikausi kausi;
        QString virhe;
        if( !McpApu::tilikausi(parametrit, "tilikausi", kausi, virhe)) { valmis(McpTulos::epaonnistui(virhe)); return; }
        int kohdennus = 0;
        bool kohdennusAnnettu = false;
        if( !kohdennusParametri(parametrit, "kohdennus", kohdennus, kohdennusAnnettu, virhe)) {
            valmis(McpTulos::epaonnistui(virhe)); return;
        }
        const bool erittely = totuus(parametrit, "erittely", false);

        McpKutsu::Attribuutit attribuutit;
        if( erittely)
            attribuutit.append({QStringLiteral("kohdennukset"), QString()});
        else if( kohdennusAnnettu)
            attribuutit.append({QStringLiteral("kohdennus"), QString::number(kohdennus)});

        McpKutsu::hae(budjettiPolku(kausi), attribuutit,
            [valmis, kausi, erittely, kohdennus, kohdennusAnnettu](const QVariant& vastaus) {
                const BudjettiMuutos::TiliHaku tilit = BudjettiMuutos::kirjanpidonTilit();
                QJsonArray rivit;
                BudjettiMuutos::Summat summat;

                if( erittely) {
                    const BudjettiMuutos::Sentit sentit = BudjettiMuutos::sentteina(vastaus.toMap());
                    for(auto it = sentit.constBegin(); it != sentit.constEnd(); ++it) {
                        const int kid = it.key().first;
                        if( kohdennusAnnettu && !kuuluuKohdennukseen(kid, kohdennus))
                            continue;
                        const BudjettiMuutos::TiliTieto tieto = tilit(it.key().second);
                        rivit.append(QJsonObject{
                            {"tili", it.key().second},
                            {"nimi", tieto.nimi},
                            {"laji", lajiTekstina(tieto)},
                            {"kohdennus", kid},
                            {"kohdennus_nimi", McpApu::kohdennuksenNimi(kid)},
                            {"euro", BudjettiMuutos::euroina(it.value())}
                        });
                        lisaaSummaan(summat, tieto, it.value());
                    }
                } else {
                    const QMap<int, qlonglong> sentit = tilisummat(vastaus);
                    for(auto it = sentit.constBegin(); it != sentit.constEnd(); ++it) {
                        const BudjettiMuutos::TiliTieto tieto = tilit(it.key());
                        rivit.append(QJsonObject{
                            {"tili", it.key()},
                            {"nimi", tieto.nimi},
                            {"laji", lajiTekstina(tieto)},
                            {"euro", BudjettiMuutos::euroina(it.value())}
                        });
                        lisaaSummaan(summat, tieto, it.value());
                    }
                }

                QJsonObject tulos{
                    {"tilikausi", McpApu::tilikausiJson(kausi)},
                    {"erittely", erittely},
                    {"etumerkit", QString::fromUtf8(ETUMERKKI_OHJE)},
                    {"rivit", rivit},
                    {"riveja", rivit.size()},
                    {"summat", BudjettiMuutos::summatJson(summat)}
                };
                if( kohdennusAnnettu)
                    tulos.insert("kohdennus", kohdennusJson(kohdennus));
                if( rivit.isEmpty())
                    tulos.insert("huomautus", QObject::tr("Tilikaudelle ei ole budjettia (tai valitulle kohdennukselle ei ole budjetoitu)."));
                valmis(McpTulos::ok(tulos));
            },
            [valmis](const QString& virhe) { valmis(McpTulos::epaonnistui(virhe)); });
    }
};

// ---------------------------------------------------------------------------
// budjettivertailu
// ---------------------------------------------------------------------------

class BudjettivertailuTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("budjettivertailu"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Vertaa tilikauden budjettia toteumaan tileittäin samoin kuin Kitsaksen budjettivertailuraportti. "
            "Toteuma lasketaan tilikauden alusta loppupvm:ään (oletus: tänään tai kauden loppu, jos se on aiemmin), "
            "budjetti on koko tilikauden budjetti – vertaa keskeneräisellä kaudella myös kulunut_aika_prosentti-arvoon. "
            "ETUMERKIT: tulot positiivisia, menot negatiivisia sekä budjetissa että toteumassa. "
            "erotus = toteuma - budjetti, joten positiivinen erotus parantaa aina tulosta (enemmän tuloja tai vähemmän menoja). "
            "toteutuma_prosentti = toteuma / budjetti * 100 (null, jos budjetti on 0). "
            "kohdennus rajaa sekä budjetin että toteuman kohdennukseen ja sen alikohdennuksiin.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"({
            "type": "object",
            "properties": {
                "tilikausi": {"type": "string", "description": "Tilikauden alkupäivä VVVV-KK-PP, mikä tahansa kauden päivä tai vuosi VVVV. Oletus: nykyinen tilikausi."},
                "kohdennus": {"type": ["integer", "string"], "description": "Valinnainen kohdennuksen id (tai nimi)."},
                "loppupvm": {"type": "string", "description": "Toteuman viimeinen päivä VVVV-KK-PP tilikauden sisällä. Oletus: tänään tai kauden loppu, jos se on aiemmin."}
            }
        })");
    }

    qlonglong oikeus() const override { return YhteysModel::BUDJETTI; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        McpValmis valmis = kerran(valmisFunktio);
        if( !kirjanpitoAuki()) { valmis(McpTulos::epaonnistui(eiKirjanpitoa())); return; }

        Tilikausi kausi;
        QString virhe;
        if( !McpApu::tilikausi(parametrit, "tilikausi", kausi, virhe)) { valmis(McpTulos::epaonnistui(virhe)); return; }
        int kohdennus = 0;
        bool kohdennusAnnettu = false;
        if( !kohdennusParametri(parametrit, "kohdennus", kohdennus, kohdennusAnnettu, virhe)) {
            valmis(McpTulos::epaonnistui(virhe)); return;
        }

        QDate loppupvm;
        if( annettu(parametrit, "loppupvm")) {
            loppupvm = McpApu::pvm(parametrit, "loppupvm");
            if( !loppupvm.isValid()) {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametri loppupvm on virheellinen. Käytä muotoa VVVV-KK-PP."))); return;
            }
            if( loppupvm < kausi.alkaa() || loppupvm > kausi.paattyy()) {
                valmis(McpTulos::epaonnistui(QObject::tr("loppupvm %1 ei ole tilikaudella %2 – %3.")
                    .arg(loppupvm.toString(Qt::ISODate), kausi.alkaa().toString(Qt::ISODate), kausi.paattyy().toString(Qt::ISODate))));
                return;
            }
        } else {
            const QDate tanaan = kp()->paivamaara();
            loppupvm = tanaan > kausi.paattyy() ? kausi.paattyy()
                     : (tanaan < kausi.alkaa() ? kausi.alkaa() : tanaan);
        }

        McpKutsu::Attribuutit budjettiAttr;
        McpKutsu::Attribuutit saldoAttr{
            {QStringLiteral("alkupvm"), kausi.alkaa().toString(Qt::ISODate)},
            {QStringLiteral("pvm"), loppupvm.toString(Qt::ISODate)},
            {QStringLiteral("tuloslaskelma"), QString()}
        };
        if( kohdennusAnnettu) {
            budjettiAttr.append({QStringLiteral("kohdennus"), QString::number(kohdennus)});
            saldoAttr.append({QStringLiteral("kohdennus"), QString::number(kohdennus)});
        }

        McpKokoaja* kokoaja = new McpKokoaja(2,
            [valmis, kausi, loppupvm, kohdennus, kohdennusAnnettu](const QList<QVariant>& tulokset) {
                const QMap<int, qlonglong> budjetti = tilisummat(tulokset.value(0));
                const QMap<int, qlonglong> toteuma = tilisummat(tulokset.value(1));

                QMap<int, bool> tilit;
                for(auto it = budjetti.constBegin(); it != budjetti.constEnd(); ++it) tilit.insert(it.key(), true);
                for(auto it = toteuma.constBegin(); it != toteuma.constEnd(); ++it) tilit.insert(it.key(), true);

                const BudjettiMuutos::TiliHaku tiliHaku = BudjettiMuutos::kirjanpidonTilit();
                BudjettiMuutos::Summat bSumma, tSumma;
                QJsonArray rivit;
                for(auto it = tilit.constBegin(); it != tilit.constEnd(); ++it) {
                    const int tili = it.key();
                    const BudjettiMuutos::TiliTieto tieto = tiliHaku(tili);
                    if( tieto.loytyy && !tieto.tulostili)
                        continue;
                    const qlonglong b = budjetti.value(tili, 0);
                    const qlonglong t = toteuma.value(tili, 0);
                    rivit.append(QJsonObject{
                        {"tili", tili},
                        {"nimi", tieto.nimi},
                        {"laji", lajiTekstina(tieto)},
                        {"budjetti", BudjettiMuutos::euroina(b)},
                        {"toteuma", BudjettiMuutos::euroina(t)},
                        {"erotus", BudjettiMuutos::euroina(t - b)},
                        {"toteutuma_prosentti", prosentti(t, b)}
                    });
                    lisaaSummaan(bSumma, tieto, b);
                    lisaaSummaan(tSumma, tieto, t);
                }

                auto summaRivi = [](qlonglong b, qlonglong t) {
                    return QJsonObject{
                        {"budjetti", BudjettiMuutos::euroina(b)},
                        {"toteuma", BudjettiMuutos::euroina(t)},
                        {"erotus", BudjettiMuutos::euroina(t - b)},
                        {"toteutuma_prosentti", prosentti(t, b)}
                    };
                };
                QJsonObject summat{
                    {"tulot", summaRivi(bSumma.tulot, tSumma.tulot)},
                    {"menot", summaRivi(bSumma.menot, tSumma.menot)},
                    {"tulos", summaRivi(bSumma.tulos(), tSumma.tulos())}
                };
                if( bSumma.muut || tSumma.muut)
                    summat.insert("muut", summaRivi(bSumma.muut, tSumma.muut));

                const qint64 paivia = kausi.alkaa().daysTo(kausi.paattyy()) + 1;
                const qint64 kulunut = kausi.alkaa().daysTo(loppupvm) + 1;

                QJsonObject tulos{
                    {"tilikausi", McpApu::tilikausiJson(kausi)},
                    {"toteuma_alkaa", kausi.alkaa().toString(Qt::ISODate)},
                    {"toteuma_loppuu", loppupvm.toString(Qt::ISODate)},
                    {"kulunut_aika_prosentti", paivia > 0 ? std::round(1000.0 * kulunut / paivia) / 10.0 : 100.0},
                    {"etumerkit", QObject::tr("%1 erotus = toteuma - budjetti (positiivinen = tulosta parantava).")
                                      .arg(QString::fromUtf8(ETUMERKKI_OHJE))},
                    {"rivit", rivit},
                    {"summat", summat}
                };
                if( kohdennusAnnettu)
                    tulos.insert("kohdennus", kohdennusJson(kohdennus));
                if( budjetti.isEmpty())
                    tulos.insert("huomautus", QObject::tr("Tilikaudelle ei ole budjettia, joten budjettisarake on nolla."));
                valmis(McpTulos::ok(tulos));
            },
            [valmis](const QString& virhe) { valmis(McpTulos::epaonnistui(virhe)); });

        McpKutsu::hae(budjettiPolku(kausi), budjettiAttr, kokoaja->okIndeksille(0), kokoaja->virheFunktio());
        McpKutsu::hae(QStringLiteral("/saldot"), saldoAttr, kokoaja->okIndeksille(1), kokoaja->virheFunktio());
    }
};

// ---------------------------------------------------------------------------
// budjetti_pohja
// ---------------------------------------------------------------------------

class BudjettiPohjaTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("budjetti_pohja"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Muodostaa budjettiehdotuksen kohdetilikaudelle aiemman kauden budjetista (lahde=budjetti, kohdennukset säilyvät) "
            "tai toteumasta (lahde=toteuma, kaikki kohdennukselle 0 = Yleinen). Jokainen summa kerrotaan kertoimella "
            "(esim. 1.03 = +3 %) ja pyöristetään pyoristys-parametrin tarkkuuteen euroina (esim. 10 tai 100; 0 = senttiin). "
            "ETUMERKIT säilyvät: tulot positiivisia, menot negatiivisia; kerroin 1.03 kasvattaa siis sekä tuloja että menoja 3 %. "
            "EI TALLENNA MITÄÄN. Palautetut rivit ovat suoraan budjetti_kirjoita-työkalun rivit-parametrin muodossa "
            "(ylimääräiset kentät nimi ja kohdennus_nimi ohitetaan). Voit muokata rivejä ennen tallennusta. "
            "Vastaus kertoo myös kohdekauden nykyisen budjetin, jotta osaat valita tilan yhdista tai korvaa.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"({
            "type": "object",
            "properties": {
                "lahde": {"type": "string", "enum": ["budjetti", "toteuma"], "description": "Ehdotuksen pohja: aiemman kauden budjetti tai toteutunut tuloslaskelma."},
                "lahde_tilikausi": {"type": "string", "description": "Lähdekausi: alkupäivä VVVV-KK-PP, kauden päivä tai vuosi VVVV. Oletus: nykyinen tilikausi."},
                "kohde_tilikausi": {"type": "string", "description": "Kausi, jolle budjetti laaditaan (alkupäivä VVVV-KK-PP, kauden päivä tai vuosi). Kauden pitää olla olemassa Kitsaksessa."},
                "kerroin": {"type": "number", "default": 1.0, "description": "Kerroin kaikille summille, esim. 1.05 = +5 %."},
                "pyoristys": {"type": "number", "default": 0, "description": "Pyöristystarkkuus euroina, esim. 10 tai 100. 0 = senttiin."},
                "sailyta_kohdennukset": {"type": "boolean", "default": true, "description": "Vain lahde=budjetti: false yhdistää kaikki kohdennukset kohdennukselle 0."}
            },
            "required": ["lahde", "kohde_tilikausi"]
        })");
    }

    qlonglong oikeus() const override { return YhteysModel::BUDJETTI; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        McpValmis valmis = kerran(valmisFunktio);
        if( !kirjanpitoAuki()) { valmis(McpTulos::epaonnistui(eiKirjanpitoa())); return; }

        const QString lahde = parametrit.value("lahde").toString().trimmed().toLower();
        if( lahde != "budjetti" && lahde != "toteuma") {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrin lahde pitää olla budjetti tai toteuma."))); return;
        }
        if( !annettu(parametrit, "kohde_tilikausi")) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametri kohde_tilikausi puuttuu."))); return;
        }
        Tilikausi lahdeKausi, kohdeKausi;
        QString virhe;
        if( !McpApu::tilikausi(parametrit, "lahde_tilikausi", lahdeKausi, virhe) ||
            !McpApu::tilikausi(parametrit, "kohde_tilikausi", kohdeKausi, virhe)) {
            valmis(McpTulos::epaonnistui(virhe + QObject::tr(" Jos kohdekautta ei vielä ole, pyydä käyttäjää luomaan se Kitsaksessa (Asetukset → Tilikaudet).")));
            return;
        }
        double kerroin = 1.0;
        if( !desimaali(parametrit, "kerroin", 1.0, kerroin) || kerroin < 0.0 || kerroin > 100.0) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrin kerroin pitää olla luku väliltä 0–100 (esim. 1.03)."))); return;
        }
        double pyoristys = 0.0;
        if( !desimaali(parametrit, "pyoristys", 0.0, pyoristys) || pyoristys < 0.0 || pyoristys > 1.0e6) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrin pyoristys pitää olla ei-negatiivinen luku euroina (esim. 10)."))); return;
        }
        const bool sailytaKohdennukset = totuus(parametrit, "sailyta_kohdennukset", true);
        const bool toteumasta = lahde == "toteuma";

        McpKokoaja* kokoaja = new McpKokoaja(2,
            [valmis, lahdeKausi, kohdeKausi, kerroin, pyoristys, sailytaKohdennukset, toteumasta, lahde]
            (const QList<QVariant>& tulokset) {
                // Lähde sentteinä (kohdennus, tili)
                BudjettiMuutos::Sentit lahdeSentit;
                if( toteumasta) {
                    const QMap<int, qlonglong> saldot = tilisummat(tulokset.value(0));
                    for(auto it = saldot.constBegin(); it != saldot.constEnd(); ++it)
                        lahdeSentit.insert(BudjettiMuutos::Avain(0, it.key()), it.value());
                } else {
                    const BudjettiMuutos::Sentit budjetti = BudjettiMuutos::sentteina(tulokset.value(0).toMap());
                    for(auto it = budjetti.constBegin(); it != budjetti.constEnd(); ++it) {
                        const BudjettiMuutos::Avain avain(sailytaKohdennukset ? it.key().first : 0, it.key().second);
                        lahdeSentit[avain] += it.value();
                    }
                }

                const BudjettiMuutos::TiliHaku tilit = BudjettiMuutos::kirjanpidonTilit();
                const BudjettiMuutos::KohdennusHaku kohdennukset = BudjettiMuutos::kirjanpidonKohdennukset();
                const qlonglong pyoristysSnt = qRound64(pyoristys * 100.0);

                QJsonArray rivit;
                QStringList ohitetut;
                BudjettiMuutos::Summat summat, lahdeSummat;
                for(auto it = lahdeSentit.constBegin(); it != lahdeSentit.constEnd(); ++it) {
                    const int kid = it.key().first;
                    const int tili = it.key().second;
                    const BudjettiMuutos::TiliTieto tieto = tilit(tili);
                    if( !tieto.loytyy || !tieto.tulostili) {
                        ohitetut.append(QObject::tr("Tili %1 ohitettu: ei tuloslaskelman tili nykyisessä tilikartassa.").arg(tili));
                        continue;
                    }
                    const BudjettiMuutos::KohdennusTieto kt = kohdennukset(kid);
                    if( !kt.loytyy || kt.merkkaus) {
                        ohitetut.append(QObject::tr("Tili %1, kohdennus %2 ohitettu: kohdennusta ei ole tai se on merkkaus.").arg(tili).arg(kid));
                        continue;
                    }
                    if( kt.paattyy.isValid() && kt.paattyy < kohdeKausi.alkaa()) {
                        ohitetut.append(QObject::tr("Tili %1, kohdennus %2 %3 ohitettu: kohdennus on päättynyt %4.")
                                            .arg(tili).arg(kid).arg(kt.nimi, kt.paattyy.toString(Qt::ISODate)));
                        continue;
                    }
                    lisaaSummaan(lahdeSummat, tieto, it.value());

                    double arvo = static_cast<double>(it.value()) * kerroin;
                    qlonglong sentit = pyoristysSnt > 0
                        ? qRound64(arvo / static_cast<double>(pyoristysSnt)) * pyoristysSnt
                        : qRound64(arvo);
                    if( sentit == 0)
                        continue;
                    rivit.append(QJsonObject{
                        {"tili", tili},
                        {"kohdennus", kid},
                        {"euro", BudjettiMuutos::euroina(sentit)},
                        {"nimi", tieto.nimi},
                        {"kohdennus_nimi", kt.nimi}
                    });
                    lisaaSummaan(summat, tieto, sentit);
                }

                // Kohdekauden nykyinen budjetti
                const BudjettiMuutos::Sentit kohdeNyt = BudjettiMuutos::sentteina(tulokset.value(1).toMap());
                BudjettiMuutos::Summat kohdeSummat;
                for(auto it = kohdeNyt.constBegin(); it != kohdeNyt.constEnd(); ++it)
                    lisaaSummaan(kohdeSummat, tilit(it.key().second), it.value());

                QJsonObject tulos{
                    {"lahde", lahde},
                    {"lahde_tilikausi", McpApu::tilikausiJson(lahdeKausi)},
                    {"kohde_tilikausi", McpApu::tilikausiJson(kohdeKausi)},
                    {"kerroin", kerroin},
                    {"pyoristys", pyoristys},
                    {"etumerkit", QString::fromUtf8(ETUMERKKI_OHJE)},
                    {"rivit", rivit},
                    {"riveja", rivit.size()},
                    {"summat", BudjettiMuutos::summatJson(summat)},
                    {"lahteen_summat", BudjettiMuutos::summatJson(lahdeSummat)},
                    {"kohdekauden_nykyinen_budjetti", QJsonObject{
                         {"riveja", static_cast<int>(kohdeNyt.size())},
                         {"summat", BudjettiMuutos::summatJson(kohdeSummat)}
                     }},
                    {"ohje", QObject::tr("Mitään ei tallennettu. Tallenna kutsumalla budjetti_kirjoita: tilikausi=%1, rivit=nämä rivit, "
                                         "tila=%2, ensin kuivaharjoitus=true ja käyttäjän hyväksynnän jälkeen kuivaharjoitus=false.")
                                 .arg(kohdeKausi.alkaa().toString(Qt::ISODate),
                                      kohdeNyt.isEmpty() ? QStringLiteral("korvaa (kohdekaudella ei ole budjettia)")
                                                         : QStringLiteral("korvaa (koko nykyinen budjetti korvataan) tai yhdista (vain annetut rivit muuttuvat)"))}
                };
                if( !ohitetut.isEmpty())
                    tulos.insert("ohitetut", QJsonArray::fromStringList(ohitetut));
                if( toteumasta && lahdeKausi.paattyy() > kp()->paivamaara())
                    tulos.insert("huomautus", QObject::tr("Lähdekausi on kesken: toteuma sisältää vain tähän mennessä kirjatut viennit."));
                if( McpApu::lukittu(kohdeKausi) || kohdeKausi.paattyy() < kp()->paivamaara())
                    tulos.insert("varoitus", QObject::tr("Kohdekausi on päättynyt tai lukittu, joten budjetti_kirjoita ei voi tallentaa sille."));
                valmis(McpTulos::ok(tulos));
            },
            [valmis](const QString& virhe) { valmis(McpTulos::epaonnistui(virhe)); });

        if( toteumasta) {
            McpKutsu::hae(QStringLiteral("/saldot"), {
                              {QStringLiteral("alkupvm"), lahdeKausi.alkaa().toString(Qt::ISODate)},
                              {QStringLiteral("pvm"), lahdeKausi.paattyy().toString(Qt::ISODate)},
                              {QStringLiteral("tuloslaskelma"), QString()} },
                          kokoaja->okIndeksille(0), kokoaja->virheFunktio());
        } else {
            McpKutsu::hae(budjettiPolku(lahdeKausi), {{QStringLiteral("kohdennukset"), QString()}},
                          kokoaja->okIndeksille(0), kokoaja->virheFunktio());
        }
        McpKutsu::hae(budjettiPolku(kohdeKausi), {{QStringLiteral("kohdennukset"), QString()}},
                      kokoaja->okIndeksille(1), kokoaja->virheFunktio());
    }
};

// ---------------------------------------------------------------------------
// budjetti_kirjoita
// ---------------------------------------------------------------------------

/** Kirjoitusoperaation tila asynkronisten vaiheiden välillä */
struct Kirjoitus
{
    Tilikausi kausi;
    BudjettiMuutos::Tila tila = BudjettiMuutos::Yhdista;
    QVariantMap nykyinen;               // budjetti ennen muutosta (GET ?kohdennukset)
    std::shared_ptr<BudjettiMuutos> muutos;
    QString kirjanpito;
    YhteysModel* yhteys = nullptr;
    bool pilvi = false;
    QElapsedTimer kello;
    std::shared_ptr<bool> vaihtui = std::make_shared<bool>(false);
    QMetaObject::Connection vaihtoVahti;
    McpValmis valmis;

    void lopeta(const McpTulos& tulos)
    {
        QObject::disconnect(vaihtoVahti);
        valmis(tulos);
    }

    bool samaKirjanpito() const
    {
        return !*vaihtui && kp()->yhteysModel() && kp()->yhteysModel() == yhteys
               && kp()->asetukset()->nimi() == kirjanpito
               && kp()->onkoPilvessa() == pilvi;
    }

    QString kausiTeksti() const
    {
        return QStringLiteral("%1 – %2").arg(kausi.alkaa().toString("dd.MM.yyyy"), kausi.paattyy().toString("dd.MM.yyyy"));
    }
};
using KirjoitusPtr = std::shared_ptr<Kirjoitus>;

bool kirjoitaVarmuuskopio(const Kirjoitus& k, QString& polku, QString& virhe)
{
    const QString perus = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if( perus.isEmpty()) {
        virhe = QObject::tr("Varmuuskopiohakemistoa ei löydy (QStandardPaths::AppDataLocation).");
        return false;
    }
    const QString hakemisto = perus + QStringLiteral("/mcp-budjetit/") + siistiNimi(k.kirjanpito);
    if( !QDir().mkpath(hakemisto)) {
        virhe = QObject::tr("Varmuuskopiohakemiston %1 luonti epäonnistui.").arg(QDir::toNativeSeparators(hakemisto));
        return false;
    }
    const QString runko = hakemisto + QLatin1Char('/') + k.kausi.alkaa().toString(Qt::ISODate)
                          + QLatin1Char('-') + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    polku = runko + QStringLiteral(".json");
    for(int i = 2; QFile::exists(polku) && i < 100; i++)
        polku = runko + QStringLiteral("-%1.json").arg(i);

    const QJsonObject sisalto{
        {"selite", QObject::tr("Kitsaksen budjetti ennen MCP-muutosta. Muoto on sama kuin PUT /budjetti/{alkaa}: "
                               "{kohdennusId: {tili: euro}}. Palautus: budjetti_kirjoita tila=korvaa näillä riveillä.")},
        {"kirjanpito", k.kirjanpito},
        {"tallennus", k.pilvi ? QStringLiteral("pilvi") : QStringLiteral("paikallinen")},
        {"tilikausi", QJsonObject{ {"alkaa", k.kausi.alkaa().toString(Qt::ISODate)},
                                   {"loppuu", k.kausi.paattyy().toString(Qt::ISODate)} }},
        {"aika", QDateTime::currentDateTime().toString(Qt::ISODate)},
        {"tila", BudjettiMuutos::tilaTekstina(k.tila)},
        {"budjetti", QJsonObject::fromVariantMap(BudjettiMuutos::budjetiksi(k.muutos->vanhaBudjetti()))},
        {"uusi_budjetti", QJsonObject::fromVariantMap(k.muutos->uusiBudjetti())}
    };

    QSaveFile tiedosto(polku);
    if( !tiedosto.open(QIODevice::WriteOnly)) {
        virhe = QObject::tr("Varmuuskopion %1 avaaminen epäonnistui: %2").arg(QDir::toNativeSeparators(polku), tiedosto.errorString());
        return false;
    }
    tiedosto.write(QJsonDocument(sisalto).toJson(QJsonDocument::Indented));
    if( !tiedosto.commit()) {
        virhe = QObject::tr("Varmuuskopion %1 kirjoitus epäonnistui: %2").arg(QDir::toNativeSeparators(polku), tiedosto.errorString());
        return false;
    }
    return true;
}

void tarkistaTallennus(KirjoitusPtr k, const QString& varmuuskopio);

/** Hyväksynnän jälkeen: tarkistukset, varmuuskopio ja PUT */
void tallenna(KirjoitusPtr k)
{
    if( !k->samaKirjanpito()) {
        k->lopeta(McpTulos::epaonnistui(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui vahvistuksen aikana. Budjettia ei tallennettu.")));
        return;
    }
    if( k->kello.elapsed() > VIIMEINEN_KIRJOITUSHETKI_MS) {
        k->lopeta(McpTulos::epaonnistui(QObject::tr("Aikaraja ylittyi ennen tallennusta. Budjettia ei tallennettu; kutsu työkalua uudelleen.")));
        return;
    }
    if( McpApu::lukittu(k->kausi)) {
        k->lopeta(McpTulos::epaonnistui(QObject::tr("Tilikausi on lukittu. Budjettia ei tallennettu.")));
        return;
    }

    // Luetaan budjetti uudelleen: jos sitä on muutettu sillä välin (esim. Kitsaksen
    // budjetti-ikkunassa), ei kirjoiteta vanhentuneen tiedon päälle.
    McpKutsu::hae(budjettiPolku(k->kausi), {{QStringLiteral("kohdennukset"), QString()}},
        [k](const QVariant& vastaus) {
            if( !k->samaKirjanpito()) {
                k->lopeta(McpTulos::epaonnistui(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Budjettia ei tallennettu.")));
                return;
            }
            if( BudjettiMuutos::sentteina(vastaus.toMap()) != k->muutos->vanhaBudjetti()) {
                k->lopeta(McpTulos::epaonnistui(QObject::tr(
                    "Budjettia muutettiin toisaalla vahvistuksen aikana. Mitään ei tallennettu. "
                    "Aja budjetti_kirjoita uudelleen kuivaharjoituksena ajantasaisen muutoslistan saamiseksi.")));
                return;
            }

            QString varmuuskopio, virhe;
            if( !kirjoitaVarmuuskopio(*k, varmuuskopio, virhe)) {
                k->lopeta(McpTulos::epaonnistui(virhe + QObject::tr(" Budjettia ei tallennettu ilman varmuuskopiota.")));
                return;
            }

            McpKutsu::laheta(budjettiPolku(k->kausi), KpKysely::PUT, k->muutos->uusiBudjetti(),
                [k, varmuuskopio](const QVariant&) {
                    tarkistaTallennus(k, varmuuskopio);
                },
                [k, varmuuskopio](const QString& virhe) {
                    qWarning() << "MCP: budjetin tallennus epäonnistui" << k->kirjanpito
                               << k->kausi.alkaa().toString(Qt::ISODate) << virhe;
                    k->lopeta(McpTulos::epaonnistui(QObject::tr("Budjetin tallennus epäonnistui: %1. Vanha budjetti on varmuuskopioitu: %2")
                                                        .arg(virhe, QDir::toNativeSeparators(varmuuskopio))));
                });
        },
        [k](const QString& virhe) {
            k->lopeta(McpTulos::epaonnistui(QObject::tr("Budjetin uudelleenluku ennen tallennusta epäonnistui: %1. Mitään ei tallennettu.").arg(virhe)));
        });
}

/** PUTin jälkeen: luetaan takaisin, verrataan, ilmoitetaan */
void tarkistaTallennus(KirjoitusPtr k, const QString& varmuuskopio)
{
    const QString kopioPolku = QDir::toNativeSeparators(varmuuskopio);
    McpKutsu::hae(budjettiPolku(k->kausi), {{QStringLiteral("kohdennukset"), QString()}},
        [k, kopioPolku](const QVariant& vastaus) {
            const BudjettiMuutos::Sentit tallennettu = BudjettiMuutos::sentteina(vastaus.toMap());
            const BudjettiMuutos::Sentit odotettu = k->muutos->uusiSentteina();

            int eroja = 0;
            BudjettiMuutos::Sentit kaikki = odotettu;
            for(auto it = tallennettu.constBegin(); it != tallennettu.constEnd(); ++it)
                kaikki.insert(it.key(), 0);
            for(auto it = kaikki.constBegin(); it != kaikki.constEnd(); ++it)
                if( tallennettu.value(it.key(), 0) != odotettu.value(it.key(), 0))
                    eroja++;

            const int muutettuja = static_cast<int>(k->muutos->muutokset().size());
            qInfo() << "MCP: budjetti tallennettu" << k->kirjanpito
                    << "tilikausi" << k->kausi.alkaa().toString(Qt::ISODate)
                    << "tila" << BudjettiMuutos::tilaTekstina(k->tila)
                    << "muutettuja rivejä" << muutettuja
                    << "tarkistuksen eroja" << eroja
                    << "varmuuskopio" << kopioPolku;

            if( eroja) {
                emit kp()->onni(QObject::tr("MCP: budjetti tallennettu, mutta tarkistuksessa %1 eroa").arg(eroja), Kirjanpito::Stop);
                k->lopeta(McpTulos::epaonnistui(QObject::tr(
                    "Budjetti tallennettiin, mutta takaisin luettu budjetti poikkeaa odotetusta %1 rivillä. "
                    "Tarkista budjetti työkalulla budjetti (erittely=true). Vanha budjetti on varmuuskopioitu: %2")
                    .arg(eroja).arg(kopioPolku)));
                return;
            }

            emit kp()->onni(QObject::tr("MCP: budjetti tallennettu (%1 muutettua riviä)").arg(muutettuja), Kirjanpito::Onnistui);

            const BudjettiMuutos::Summat jalkeen = k->muutos->summatJalkeen();
            QJsonObject tulos{
                {"tallennettu", true},
                {"tilikausi", McpApu::tilikausiJson(k->kausi)},
                {"tila", BudjettiMuutos::tilaTekstina(k->tila)},
                {"muutettuja_riveja", muutettuja},
                {"budjetin_riveja", static_cast<int>(tallennettu.size())},
                {"summat", QJsonObject{
                     {"ennen", BudjettiMuutos::summatJson(k->muutos->summatEnnen())},
                     {"jalkeen", BudjettiMuutos::summatJson(jalkeen)}
                 }},
                {"tarkistus", QObject::tr("Budjetti luettiin takaisin ja se vastaa tallennettua.")},
                {"varmuuskopio", kopioPolku}
            };
            k->lopeta(McpTulos::ok(tulos));
        },
        [k, kopioPolku](const QString& virhe) {
            emit kp()->onni(QObject::tr("MCP: budjetti tallennettu"), Kirjanpito::Onnistui);
            qInfo() << "MCP: budjetti tallennettu" << k->kirjanpito << k->kausi.alkaa().toString(Qt::ISODate)
                    << "(tarkistusluku epäonnistui:" << virhe << ")";
            k->lopeta(McpTulos::epaonnistui(QObject::tr(
                "Budjetti tallennettiin, mutta sen takaisinluku tarkistusta varten epäonnistui: %1. "
                "Tarkista budjetti työkalulla budjetti. Vanha budjetti on varmuuskopioitu: %2").arg(virhe, kopioPolku)));
        });
}

class BudjettiKirjoitaTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("budjetti_kirjoita"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Muuttaa tilikauden budjettia. TÄRKEÄÄ: kutsu AINA ensin kuivaharjoitus=true (oletus), joka ei tallenna mitään "
            "vaan palauttaa muutoslistan (tili, kohdennus, vanha, uusi, erotus) ja kokonaissummat ennen/jälkeen. "
            "Näytä muutokset käyttäjälle ja kutsu vasta sitten uudelleen samoilla parametreilla kuivaharjoitus=false. "
            "Tallennettaessa Kitsas näyttää käyttäjälle vahvistusikkunan (oletusasetus), johon käyttäjän on vastattava "
            "Kitsaksessa noin 90 sekunnin kuluessa; hylkäys palauttaa virheen. "
            "Rivit: [{tili, kohdennus (oletus 0 = Yleinen), euro}]. Vain tuloslaskelman tilit; "
            "ETUMERKIT: tulot positiivisina, menot NEGATIIVISINA (esim. vuokrakulu -12000), budjetoitu tulos = rivien summa. "
            "Budjetti on koko tilikauden summa tiliä ja kohdennusta kohden. "
            "Kitsas tallentaa aina koko kauden budjetin kerralla (PUT korvaa kaiken): "
            "tila=yhdista (oletus) säilyttää muut nykyiset rivit ja muuttaa vain annetut; euro 0 poistaa rivin. "
            "tila=korvaa poistaa kaikki rivit, joita ei anneta. Vain käynnissä olevalle tai tulevalle, lukitsemattomalle kaudelle. "
            "Ennen tallennusta vanha budjetti varmuuskopioidaan JSON-tiedostoon, ja tallennus tarkistetaan lukemalla takaisin.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"({
            "type": "object",
            "properties": {
                "tilikausi": {"type": "string", "description": "Tilikauden alkupäivä VVVV-KK-PP, kauden päivä tai vuosi VVVV. Oletus: nykyinen tilikausi."},
                "rivit": {
                    "type": "array",
                    "description": "Budjettirivit. Sama tili+kohdennus saa esiintyä vain kerran.",
                    "items": {
                        "type": "object",
                        "properties": {
                            "tili": {"type": ["integer", "string"], "description": "Tuloslaskelman tilin numero, esim. 3000 tai 4000."},
                            "kohdennus": {"type": ["integer", "string"], "default": 0, "description": "Kohdennuksen id, 0 = Yleinen (ei kohdennusta)."},
                            "euro": {"type": ["number", "string"], "description": "Koko tilikauden budjetti euroina, tulot +, menot -. 0 poistaa rivin."}
                        },
                        "required": ["tili", "euro"]
                    }
                },
                "tila": {"type": "string", "enum": ["yhdista", "korvaa"], "default": "yhdista", "description": "yhdista = muuta vain annetut rivit; korvaa = koko kauden budjetti on pelkästään annetut rivit."},
                "kuivaharjoitus": {"type": "boolean", "default": true, "description": "true = vain esikatselu, mitään ei tallenneta. false = tallenna (käyttäjän vahvistuksen jälkeen)."}
            },
            "required": ["rivit"]
        })");
    }

    qlonglong oikeus() const override { return YhteysModel::BUDJETTI; }
    bool kirjoittaa() const override { return true; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        KirjoitusPtr k = std::make_shared<Kirjoitus>();
        k->kello.start();
        k->valmis = kerran(valmisFunktio);

        if( !kirjanpitoAuki()) { k->lopeta(McpTulos::epaonnistui(eiKirjanpitoa())); return; }

        QString virhe;
        if( !McpApu::tilikausi(parametrit, "tilikausi", k->kausi, virhe)) { k->lopeta(McpTulos::epaonnistui(virhe)); return; }
        if( McpApu::lukittu(k->kausi)) {
            k->lopeta(McpTulos::epaonnistui(QObject::tr("Tilikausi %1 on lukittu (tilit päätetty %2). Lukitun kauden budjettia ei voi muuttaa.")
                                                .arg(k->kausiTeksti(), kp()->tilitpaatetty().toString(Qt::ISODate))));
            return;
        }
        if( k->kausi.paattyy() < kp()->paivamaara()) {
            k->lopeta(McpTulos::epaonnistui(QObject::tr("Tilikausi %1 on jo päättynyt. MCP:n kautta voi muuttaa vain käynnissä olevan tai tulevan kauden budjettia.")
                                                .arg(k->kausiTeksti())));
            return;
        }
        if( !BudjettiMuutos::tulkitseTila(parametrit.value("tila").toString(), k->tila)) {
            k->lopeta(McpTulos::epaonnistui(QObject::tr("Parametrin tila pitää olla yhdista tai korvaa."))); return;
        }
        if( !parametrit.value("rivit").isArray()) {
            k->lopeta(McpTulos::epaonnistui(QObject::tr("Parametri rivit puuttuu tai ei ole lista [{tili, kohdennus, euro}]."))); return;
        }
        const QVariantList rivit = parametrit.value("rivit").toArray().toVariantList();
        const bool kuivaharjoitus = totuus(parametrit, "kuivaharjoitus", true);

        k->kirjanpito = kp()->asetukset()->nimi();
        k->yhteys = kp()->yhteysModel();
        k->pilvi = kp()->onkoPilvessa();
        std::shared_ptr<bool> vaihtui = k->vaihtui;
        k->vaihtoVahti = QObject::connect(kp(), &Kirjanpito::tietokantaVaihtui, kp(), [vaihtui] { *vaihtui = true; });

        McpKutsu::hae(budjettiPolku(k->kausi), {{QStringLiteral("kohdennukset"), QString()}},
            [k, rivit, kuivaharjoitus](const QVariant& vastaus) {
                k->nykyinen = vastaus.toMap();
                k->muutos = std::make_shared<BudjettiMuutos>();
                k->muutos->asetaKausi(k->kausi.alkaa(), k->kausi.paattyy());

                if( !k->muutos->laske(k->nykyinen, rivit, k->tila)) {
                    k->lopeta(McpTulos::epaonnistui(QObject::tr("Budjettia ei tallennettu, koska riveissä on virheitä:\n- %1")
                                                        .arg(k->muutos->virheet().join(QStringLiteral("\n- ")))));
                    return;
                }

                QJsonObject tulos = k->muutos->json();
                tulos.insert("tilikausi", McpApu::tilikausiJson(k->kausi));
                tulos.insert("tila", BudjettiMuutos::tilaTekstina(k->tila));
                tulos.insert("etumerkit", QString::fromUtf8(ETUMERKKI_OHJE));
                tulos.insert("budjetin_riveja_jalkeen", static_cast<int>(k->muutos->uusiSentteina().size()));

                if( !k->muutos->onkoMuutoksia()) {
                    tulos.insert("tallennettu", false);
                    tulos.insert("ohje", QObject::tr("Annetut rivit eivät muuta budjettia. Mitään ei tallennettu."));
                    k->lopeta(McpTulos::ok(tulos));
                    return;
                }

                if( kuivaharjoitus) {
                    tulos.insert("kuivaharjoitus", true);
                    tulos.insert("tallennettu", false);
                    tulos.insert("ohje", McpAsetukset::vaadiVahvistus()
                        ? QObject::tr("Mitään ei tallennettu. Näytä muutokset käyttäjälle. Tallenna kutsumalla budjetti_kirjoita uudelleen "
                                      "samoilla parametreilla ja kuivaharjoitus=false; Kitsas pyytää silloin käyttäjältä vahvistuksen "
                                      "omassa ikkunassaan (vastattava noin 90 sekunnin kuluessa).")
                        : QObject::tr("Mitään ei tallennettu. Näytä muutokset käyttäjälle ja pyydä hyväksyntä. Tallenna kutsumalla "
                                      "budjetti_kirjoita uudelleen samoilla parametreilla ja kuivaharjoitus=false. "
                                      "HUOM: vahvistusikkuna on poistettu käytöstä Kitsaksen asetuksissa, joten tallennus tehdään heti."));
                    k->lopeta(McpTulos::ok(tulos));
                    return;
                }

                if( !k->samaKirjanpito()) {
                    k->lopeta(McpTulos::epaonnistui(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Budjettia ei tallennettu.")));
                    return;
                }

                if( !McpAsetukset::vaadiVahvistus()) {
                    tallenna(k);
                    return;
                }

                // Dialogi sulkeutuu itsestään hyvissä ajoin ennen palvelimen 120 s aikarajaa
                const qint64 jaljella = PALVELIMEN_AIKARAJA_MS - k->kello.elapsed();
                const qint64 yla = McpVahvistusDialogi::OLETUS_AIKARAJA_S;
                const int aikaraja = static_cast<int>(std::clamp<qint64>((jaljella - 30000) / 1000, 10, yla));
                const QString kausiTeksti = k->kausi.kausitunnus().isEmpty()
                    ? k->kausiTeksti()
                    : QStringLiteral("%1 (%2)").arg(k->kausi.kausitunnus(), k->kausiTeksti());

                McpVahvistusDialogi::kysyBudjetti(k->kirjanpito, kausiTeksti, k->tila, *k->muutos,
                    [k](bool hyvaksytty) {
                        if( !hyvaksytty && !k->samaKirjanpito()) {
                            k->lopeta(McpTulos::epaonnistui(QObject::tr(
                                "Kitsaksessa avattu kirjanpito vaihtui vahvistuksen aikana. Budjettia ei tallennettu.")));
                            return;
                        }
                        if( !hyvaksytty) {
                            qInfo() << "MCP: käyttäjä hylkäsi budjetin tallennuksen" << k->kirjanpito
                                    << k->kausi.alkaa().toString(Qt::ISODate);
                            k->lopeta(McpTulos::epaonnistui(QObject::tr(
                                "Käyttäjä hylkäsi budjetin tallennuksen Kitsaksessa (tai vahvistuksen aikaraja umpeutui). "
                                "Mitään ei tallennettu. Älä yritä uudelleen kysymättä käyttäjältä.")));
                            return;
                        }
                        tallenna(k);
                    }, aikaraja);
            },
            [k](const QString& virhe) {
                k->lopeta(McpTulos::epaonnistui(QObject::tr("Nykyisen budjetin luku epäonnistui: %1").arg(virhe)));
            });
    }
};

} // namespace

void rekisteroiBudjettiTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new BudjettiTyokalu);
    lista.append(new BudjettivertailuTyokalu);
    lista.append(new BudjettiPohjaTyokalu);
    lista.append(new BudjettiKirjoitaTyokalu);
}
