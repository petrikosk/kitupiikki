/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Saldojen ja vientien työkalut:
 *   saldot         GET /saldot
 *   tilin_viennit  GET /viennit + GET /saldot (alku- ja loppusaldo)
 *
 * Reittien vastausmuodot (ks. sqlite/routes/saldotroute.cpp ja viennitroute.cpp):
 *   /saldot  -> { "tilinumero": saldo, ... }  (saldo merkkijonona "12.34" tai lukuna)
 *       Tasetilit: 1-alkuiset (vastaavaa) debet - kredit, muut kredit - debet.
 *       Tuloslaskelman tilit: kredit - debet (tulot +, menot -).
 *       Attribuutit: pvm, tase | tuloslaskelma, alkupvm, kohdennus, tili, alkusaldot
 *   /viennit -> [ { id, pvm, tili, debet, kredit, selite, kohdennus, alvkoodi,
 *                   tosite: {id, pvm, tunniste, sarja, tyyppi}, kumppani: {id, nimi}, ... } ]
 *       Nolla- ja tyhjäarvoiset kentät puuttuvat SQLite-vastauksesta.
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"

#include "db/kirjanpito.h"
#include "db/tilikausimodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tilityyppimodel.h"
#include "db/kohdennusmodel.h"
#include "db/kohdennus.h"
#include "db/yhteysmodel.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QVariantMap>
#include <QVariantList>

namespace {

// ---------------------------------------------------------------------------
// Apufunktiot
// ---------------------------------------------------------------------------

QString eiKirjanpitoa()
{
    return QObject::tr("Kitsaksessa ei ole avattu kirjanpitoa. Avaa kirjanpito Kitsaksessa ja yritä uudelleen.");
}

bool kirjanpitoAuki()
{
    return kp() && kp()->yhteysModel();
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

/**
 * Valinnainen päivämääräparametri. Puuttuva/tyhjä -> QDate() ja true,
 * virheellinen -> false ja virheilmoitus.
 */
bool valinnainenPvm(const QJsonObject& parametrit, const QString& avain, QDate& pvm, QString& virhe)
{
    pvm = QDate();
    if( !annettu(parametrit, avain))
        return true;
    pvm = QDate::fromString(parametrit.value(avain).toString().trimmed(), Qt::ISODate);
    if( !pvm.isValid()) {
        virhe = QObject::tr("Parametri %1 on virheellinen päivämäärä. Käytä muotoa VVVV-KK-PP.").arg(avain);
        return false;
    }
    return true;
}

/** Kokonaisluku parametrista (luku tai numeerinen merkkijono) */
bool kokonaisluku(const QJsonObject& parametrit, const QString& avain, int& luku)
{
    const QJsonValue arvo = parametrit.value(avain);
    if( arvo.isDouble()) {
        const double d = arvo.toDouble();
        if( d != static_cast<double>(static_cast<qlonglong>(d)))
            return false;
        luku = static_cast<int>(d);
        return true;
    }
    if( arvo.isString()) {
        bool ok = false;
        luku = arvo.toString().trimmed().toInt(&ok);
        return ok;
    }
    return false;
}

/** Sivutusparametrit; palauttaa false ja virheen, jos arvo on virheellinen */
bool sivutus(const QJsonObject& parametrit, int oletusRaja, int maksimiRaja,
             int& siirtyma, int& raja, QString& virhe)
{
    raja = oletusRaja;
    siirtyma = 0;
    if( annettu(parametrit, "raja")) {
        if( !kokonaisluku(parametrit, "raja", raja) || raja < 1) {
            virhe = QObject::tr("Parametrin raja pitää olla positiivinen kokonaisluku (enintään %1).").arg(maksimiRaja);
            return false;
        }
        raja = qMin(raja, maksimiRaja);
    }
    if( annettu(parametrit, "siirtyma")) {
        if( !kokonaisluku(parametrit, "siirtyma", siirtyma) || siirtyma < 0) {
            virhe = QObject::tr("Parametrin siirtyma pitää olla kokonaisluku, joka on vähintään 0.");
            return false;
        }
    }
    return true;
}

QString pvmTekstina(const QVariant& arvo)
{
    const QDate pvm = arvo.toDate();
    if( pvm.isValid())
        return pvm.toString(Qt::ISODate);
    return arvo.toString().left(10);
}

/** Tilin saldo /saldot-vastauksesta sentteinä (puuttuva = 0) */
qlonglong saldoVastauksesta(const QVariant& vastaus, int tilinumero)
{
    const QVariantMap map = vastaus.toMap();
    return McpApu::sentteina(map.value(QString::number(tilinumero)));
}

double euroa(qlonglong sentit)
{
    return McpApu::euro(McpApu::sentitEuroiksi(sentit));
}

QString luonne(const Tili& tili)
{
    if( tili.onko(TiliLaji::VASTAAVAA)) return QStringLiteral("vastaavaa");
    if( tili.onko(TiliLaji::VASTATTAVAA)) return QStringLiteral("vastattavaa");
    if( tili.onko(TiliLaji::TULO)) return QStringLiteral("tulo");
    if( tili.onko(TiliLaji::MENO)) return QStringLiteral("meno");
    return QStringLiteral("tuntematon");
}

// ---------------------------------------------------------------------------
// saldot
// ---------------------------------------------------------------------------

class SaldotTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("saldot"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Palauttaa tilien saldot annettuna päivänä euroina, eli taseen ja/tai tuloslaskelman tilitasolla. "
            "Tase: tilien saldot päivän pvm lopussa. Tuloslaskelma: tilien kertymä väliltä alkupvm–pvm "
            "(oletuksena pvm:n tilikauden alusta). Rivit {tili, nimi, saldo} tilinumerojärjestyksessä; "
            "nollasaldoiset tilit jätetään pois. "
            "Etumerkit: vastaavaa-tileillä saldo = debet − kredit, vastattavaa-tileillä kredit − debet "
            "(molemmat normaalisti positiivisia); tuloslaskelmassa kredit − debet eli tulot positiivisia ja "
            "menot negatiivisia. Summat: vastaavaa, vastattavaa (sisältää tilikauden tuloksen), "
            "tulot, menot (positiivisena lukuna) ja tulos (tulot − menot). "
            "Kohdennus rajaa tuloslaskelman yhdelle kustannuspaikalle, projektille tai merkkaukselle "
            "(id työkalusta kohdennukset); se ei koske tasetta.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type":"object",
            "properties":{
                "pvm":{"type":"string","format":"date","description":"Päivä (VVVV-KK-PP), jonka lopun saldot haetaan. Tuloslaskelmassa jakson loppupäivä. Oletus: kirjanpidon nykyinen päivä."},
                "raportti":{"type":"string","enum":["tase","tuloslaskelma","kaikki"],"default":"kaikki","description":"tase = vain tasetilit, tuloslaskelma = vain tulos- ja menotilit, kaikki = molemmat (oletus; jos kohdennus annetaan, oletus on tuloslaskelma)."},
                "kohdennus":{"type":"integer","minimum":0,"description":"Valinnainen kohdennuksen id (ks. työkalu kohdennukset). Rajaa tuloslaskelman tähän kohdennukseen (kustannuspaikka sisältää sille kuuluvat projektit). 0 = kohdentamattomat (Yleinen). Käytettävissä vain tuloslaskelmalle."},
                "alkupvm":{"type":"string","format":"date","description":"Valinnainen tuloslaskelman alkupäivä (VVVV-KK-PP). Oletus: pvm:n tilikauden ensimmäinen päivä. Ei vaikuta taseeseen."}
            },
            "additionalProperties":false
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::RAPORTIT; }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        if( !kirjanpitoAuki()) {
            valmis(McpTulos::epaonnistui(eiKirjanpitoa()));
            return;
        }

        QString virhe;
        QDate pvm, alkupvm;
        if( !valinnainenPvm(parametrit, "pvm", pvm, virhe) ||
            !valinnainenPvm(parametrit, "alkupvm", alkupvm, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }
        if( !pvm.isValid())
            pvm = kp()->paivamaara();

        const Tilikausi kausi = kp()->tilikaudet()->tilikausiPaivalle(pvm);
        if( !kausi.alkaa().isValid()) {
            valmis(McpTulos::epaonnistui(
                QObject::tr("Päivälle %1 ei ole tilikautta. Tilikaudet saat työkalulla tilikaudet.")
                    .arg(pvm.toString(Qt::ISODate))));
            return;
        }

        // Kohdennus
        bool kohdennuksella = false;
        int kohdennusId = 0;
        if( annettu(parametrit, "kohdennus")) {
            if( !kokonaisluku(parametrit, "kohdennus", kohdennusId) || kohdennusId < 0) {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametrin kohdennus pitää olla kohdennuksen id (kokonaisluku).")));
                return;
            }
            if( kohdennusId != 0 && kp()->kohdennukset()->kohdennus(kohdennusId).id() != kohdennusId) {
                valmis(McpTulos::epaonnistui(
                    QObject::tr("Kohdennusta %1 ei löydy. Kohdennukset saat työkalulla kohdennukset.").arg(kohdennusId)));
                return;
            }
            kohdennuksella = true;
        }

        // Raportti
        QString raportti;
        if( annettu(parametrit, "raportti")) {
            raportti = parametrit.value("raportti").toString().trimmed().toLower();
            if( raportti != "tase" && raportti != "tuloslaskelma" && raportti != "kaikki") {
                valmis(McpTulos::epaonnistui(
                    QObject::tr("Tuntematon raportti '%1'. Sallitut arvot: tase, tuloslaskelma, kaikki.").arg(raportti)));
                return;
            }
            if( kohdennuksella && raportti != "tuloslaskelma") {
                valmis(McpTulos::epaonnistui(
                    QObject::tr("Kohdennus voidaan antaa vain tuloslaskelmalle (raportti = tuloslaskelma).")));
                return;
            }
        } else {
            raportti = kohdennuksella ? QStringLiteral("tuloslaskelma") : QStringLiteral("kaikki");
        }

        const bool taseMukana = raportti != "tuloslaskelma";
        const bool tulosMukana = raportti != "tase";

        if( alkupvm.isValid()) {
            if( !tulosMukana) {
                valmis(McpTulos::epaonnistui(
                    QObject::tr("Parametri alkupvm koskee vain tuloslaskelmaa. Jätä se pois tai valitse raportti tuloslaskelma tai kaikki.")));
                return;
            }
            if( alkupvm > pvm) {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametri alkupvm ei voi olla pvm:n jälkeen.")));
                return;
            }
        }

        McpKutsu::Attribuutit attribuutit;
        attribuutit.append({"pvm", pvm.toString(Qt::ISODate)});
        if( !tulosMukana)
            attribuutit.append({"tase", QString()});
        if( !taseMukana)
            attribuutit.append({"tuloslaskelma", QString()});
        if( alkupvm.isValid())
            attribuutit.append({"alkupvm", alkupvm.toString(Qt::ISODate)});
        if( kohdennuksella)
            attribuutit.append({"kohdennus", QString::number(kohdennusId)});

        const QDate tulosAlkaa = alkupvm.isValid() ? alkupvm : kausi.alkaa();

        McpKutsu::hae("/saldot", attribuutit,
            [valmis, pvm, raportti, taseMukana, tulosMukana, tulosAlkaa, kausi,
             kohdennuksella, kohdennusId](const QVariant& vastaus) {
                valmis(McpTulos::ok(muodosta(vastaus, pvm, raportti, taseMukana, tulosMukana,
                                              tulosAlkaa, kausi, kohdennuksella, kohdennusId)));
            },
            [valmis](const QString& virhe) {
                valmis(McpTulos::epaonnistui(virhe));
            });
    }

private:
    static QJsonObject muodosta(const QVariant& vastaus, const QDate& pvm, const QString& raportti,
                                bool taseMukana, bool tulosMukana, const QDate& tulosAlkaa,
                                const Tilikausi& kausi, bool kohdennuksella, int kohdennusId)
    {
        // Lajitellaan tilinumeron mukaan (vastauksen avaimet ovat merkkijonoja)
        QMap<int, qlonglong> saldot;
        const QVariantMap map = vastaus.toMap();
        for(auto iter = map.constBegin(); iter != map.constEnd(); ++iter) {
            bool ok = false;
            const int numero = iter.key().toInt(&ok);
            if( !ok)
                continue;
            saldot[numero] += McpApu::sentteina(iter.value());
        }

        TiliModel* tilit = kp()->tilit();
        QJsonArray taseRivit;
        QJsonArray tulosRivit;
        qlonglong vastaavaa = 0, vastattavaa = 0, tulot = 0, menot = 0, tulos = 0;

        for(auto iter = saldot.constBegin(); iter != saldot.constEnd(); ++iter) {
            const int numero = iter.key();
            const qlonglong saldo = iter.value();
            if( saldo == 0)
                continue;

            const Tili tili = tilit->tiliNumerolla(numero);
            const QString alku = QString::number(numero).left(1);
            bool onTase = false;
            bool onVastaavaa = false;
            if( tili.onkoValidi()) {
                onTase = tili.onko(TiliLaji::TASE);
                onVastaavaa = tili.onko(TiliLaji::VASTAAVAA);
            } else {
                onTase = alku == "1" || alku == "2";
                onVastaavaa = alku == "1";
            }

            QJsonObject rivi{
                {"tili", numero},
                {"nimi", tili.onkoValidi() ? tili.nimi() : QString()},
                {"saldo", euroa(saldo)}
            };

            if( onTase) {
                if( !taseMukana)
                    continue;
                taseRivit.append(rivi);
                if( onVastaavaa)
                    vastaavaa += saldo;
                else
                    vastattavaa += saldo;
            } else {
                if( !tulosMukana)
                    continue;
                tulosRivit.append(rivi);
                tulos += saldo;
                if( tili.onkoValidi() && tili.onko(TiliLaji::MENO))
                    menot -= saldo;
                else if( tili.onkoValidi() && tili.onko(TiliLaji::TULO))
                    tulot += saldo;
                else if( saldo >= 0)
                    tulot += saldo;
                else
                    menot -= saldo;
            }
        }

        QJsonObject summat;
        if( taseMukana) {
            summat.insert("vastaavaa", euroa(vastaavaa));
            summat.insert("vastattavaa", euroa(vastattavaa));
            summat.insert("tase_tasmaa", vastaavaa == vastattavaa);
        }
        if( tulosMukana) {
            summat.insert("tulot", euroa(tulot));
            summat.insert("menot", euroa(menot));
            summat.insert("tulos", euroa(tulos));
        }

        QJsonObject tulosOlio{
            {"pvm", pvm.toString(Qt::ISODate)},
            {"raportti", raportti},
            {"tilikausi", McpApu::tilikausiJson(kausi)},
            {"summat", summat}
        };
        if( taseMukana)
            tulosOlio.insert("tase", taseRivit);
        if( tulosMukana) {
            tulosOlio.insert("tuloslaskelma", tulosRivit);
            tulosOlio.insert("tuloslaskelma_alkaa", tulosAlkaa.toString(Qt::ISODate));
        }
        if( kohdennuksella) {
            tulosOlio.insert("kohdennus", QJsonObject{
                {"id", kohdennusId},
                {"nimi", McpApu::kohdennuksenNimi(kohdennusId)}
            });
        }
        return tulosOlio;
    }
};

// ---------------------------------------------------------------------------
// tilin_viennit
// ---------------------------------------------------------------------------

class TilinViennitTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tilin_viennit"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Palauttaa yhden tilin viennit (pääkirjan ote) aikaväliltä alkupvm–loppupvm "
            "päivämääräjärjestyksessä sekä tilin alkusaldon (ennen alkupvm:ää) ja loppusaldon (loppupvm:n lopussa). "
            "Jokaisesta viennistä: pvm, tosite_id (käytä työkalussa tosite), tositetunnus (esim. \"12/25\"), "
            "selite, debet, kredit, saldo (juokseva saldo viennin jälkeen), kumppani ja kohdennus (id ja nimi). "
            "Etumerkit: vastaavaa-tileillä saldo = debet − kredit, muilla tileillä kredit − debet. "
            "Tulostilien saldo kertyy tilikauden alusta. Lisäksi debet_yhteensa ja kredit_yhteensa koko väliltä. "
            "Viennit on sivutettu kentässä viennit {rivit, yhteensa, siirtyma, raja, lisaa}; "
            "hae lisää kasvattamalla siirtymää.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type":"object",
            "properties":{
                "tili":{"type":"integer","description":"Tilinumero (pakollinen), esim. 1910. Tilinumerot saat työkalulla tilit."},
                "alkupvm":{"type":"string","format":"date","description":"Jakson alkupäivä VVVV-KK-PP. Oletus: nykyisen tilikauden (tai loppupvm:n tilikauden) ensimmäinen päivä."},
                "loppupvm":{"type":"string","format":"date","description":"Jakson loppupäivä VVVV-KK-PP. Oletus: alkupvm:n tilikauden (tai nykyisen tilikauden) viimeinen päivä."},
                "raja":{"type":"integer","minimum":1,"maximum":1000,"default":200,"description":"Palautettavien vientien enimmäismäärä (oletus 200, enintään 1000)."},
                "siirtyma":{"type":"integer","minimum":0,"default":0,"description":"Montako ensimmäistä vientiä ohitetaan (sivutus). Oletus 0."}
            },
            "required":["tili"],
            "additionalProperties":false
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_SELAUS; }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        if( !kirjanpitoAuki()) {
            valmis(McpTulos::epaonnistui(eiKirjanpitoa()));
            return;
        }

        // Tili
        int tilinumero = 0;
        if( !annettu(parametrit, "tili")) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametri tili (tilinumero) puuttuu.")));
            return;
        }
        if( !kokonaisluku(parametrit, "tili", tilinumero) || tilinumero <= 0) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrin tili pitää olla tilinumero (kokonaisluku), esim. 1910.")));
            return;
        }
        const Tili tili = kp()->tilit()->tiliNumerolla(tilinumero);
        if( !tili.onkoValidi()) {
            valmis(McpTulos::epaonnistui(
                QObject::tr("Tiliä %1 ei löydy tilikartasta. Tilit saat työkalulla tilit.").arg(tilinumero)));
            return;
        }

        // Aikaväli
        QString virhe;
        QDate alkupvm, loppupvm;
        if( !valinnainenPvm(parametrit, "alkupvm", alkupvm, virhe) ||
            !valinnainenPvm(parametrit, "loppupvm", loppupvm, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }
        if( !alkupvm.isValid() || !loppupvm.isValid()) {
            const QDate viite = alkupvm.isValid() ? alkupvm
                              : loppupvm.isValid() ? loppupvm
                              : kp()->paivamaara();
            const Tilikausi kausi = kp()->tilikaudet()->tilikausiPaivalle(viite);
            if( !kausi.alkaa().isValid()) {
                valmis(McpTulos::epaonnistui(
                    QObject::tr("Päivälle %1 ei ole tilikautta, joten oletusaikaväliä ei voi päätellä. "
                                "Anna alkupvm ja loppupvm.").arg(viite.toString(Qt::ISODate))));
                return;
            }
            if( !alkupvm.isValid()) alkupvm = kausi.alkaa();
            if( !loppupvm.isValid()) loppupvm = kausi.paattyy();
        }
        if( alkupvm > loppupvm) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametri alkupvm ei voi olla loppupvm:n jälkeen.")));
            return;
        }

        // Sivutus
        int siirtyma = 0, raja = 200;
        if( !sivutus(parametrit, 200, 1000, siirtyma, raja, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }

        const bool tulostili = tili.onko(TiliLaji::TULOS);
        const QString numero = QString::number(tilinumero);

        // Kyselyt: 0 = viennit, 1 = loppusaldo, 2 = alkusaldo (jos tarvitaan)
        McpKutsu::Attribuutit vientiAttr{
            {"alkupvm", alkupvm.toString(Qt::ISODate)},
            {"loppupvm", loppupvm.toString(Qt::ISODate)},
            {"tili", numero}
        };

        McpKutsu::Attribuutit loppuAttr;
        McpKutsu::Attribuutit alkuAttr;
        bool alkusaldoKysely = true;
        QString huomautus;

        if( tulostili) {
            // Tulostilin saldo kertyy tilikauden alusta. Käytetään tuloslaskelmakyselyä,
            // koska /saldot?tili=... -haara ei toimi tulostileille kaikissa versioissa.
            const QDate loppuKausiAlkaa = kp()->tilikaudet()->tilikausiPaivalle(loppupvm).alkaa();
            loppuAttr.append({"pvm", loppupvm.toString(Qt::ISODate)});
            if( loppuKausiAlkaa.isValid())
                loppuAttr.append({"alkupvm", loppuKausiAlkaa.toString(Qt::ISODate)});
            loppuAttr.append({"tuloslaskelma", QString()});

            const QDate alkuKausiAlkaa = kp()->tilikaudet()->tilikausiPaivalle(alkupvm).alkaa();
            if( !alkuKausiAlkaa.isValid() || alkuKausiAlkaa >= alkupvm) {
                alkusaldoKysely = false;     // Tilikauden alussa tulostilin saldo on nolla
            } else {
                alkuAttr.append({"pvm", alkupvm.addDays(-1).toString(Qt::ISODate)});
                alkuAttr.append({"alkupvm", alkuKausiAlkaa.toString(Qt::ISODate)});
                alkuAttr.append({"tuloslaskelma", QString()});
            }
            if( alkuKausiAlkaa != loppuKausiAlkaa)
                huomautus = QObject::tr("Aikaväli ulottuu usealle tilikaudelle. Tulostilin saldo nollautuu "
                                        "tilikauden vaihtuessa, joten loppusaldo on loppupvm:n tilikauden alusta "
                                        "laskettu eikä vastaa alkusaldoa + vientejä.");
        } else {
            alkuAttr.append({"pvm", alkupvm.toString(Qt::ISODate)});
            alkuAttr.append({"tili", numero});
            alkuAttr.append({"alkusaldot", QString()});

            loppuAttr.append({"pvm", loppupvm.toString(Qt::ISODate)});
            loppuAttr.append({"tili", numero});
        }

        const bool vastaavaa = tili.onko(TiliLaji::VASTAAVAA);
        const QJsonObject tiliJson{
            {"numero", tilinumero},
            {"nimi", tili.nimi()},
            {"tyyppikoodi", tili.tyyppiKoodi()},
            {"luonne", luonne(tili)}
        };

        McpKokoaja* kokoaja = new McpKokoaja(alkusaldoKysely ? 3 : 2,
            [valmis, tilinumero, vastaavaa, tiliJson, alkupvm, loppupvm, siirtyma, raja,
             alkusaldoKysely, huomautus](const QList<QVariant>& tulokset) {
                const qlonglong alkusaldo = alkusaldoKysely ? saldoVastauksesta(tulokset.value(2), tilinumero) : 0;
                const qlonglong loppusaldo = saldoVastauksesta(tulokset.value(1), tilinumero);

                QJsonObject tulos = muodosta(tulokset.value(0), vastaavaa, alkusaldo, siirtyma, raja);
                tulos.insert("tili", tiliJson);
                tulos.insert("alkupvm", alkupvm.toString(Qt::ISODate));
                tulos.insert("loppupvm", loppupvm.toString(Qt::ISODate));
                tulos.insert("alkusaldo", euroa(alkusaldo));
                tulos.insert("loppusaldo", euroa(loppusaldo));
                if( !huomautus.isEmpty())
                    tulos.insert("huomautus", huomautus);
                valmis(McpTulos::ok(tulos));
            },
            [valmis](const QString& virhe) {
                valmis(McpTulos::epaonnistui(virhe));
            });

        McpKutsu::hae("/viennit", vientiAttr, kokoaja->okIndeksille(0), kokoaja->virheFunktio());
        McpKutsu::hae("/saldot", loppuAttr, kokoaja->okIndeksille(1), kokoaja->virheFunktio());
        if( alkusaldoKysely)
            McpKutsu::hae("/saldot", alkuAttr, kokoaja->okIndeksille(2), kokoaja->virheFunktio());
    }

private:
    static QJsonObject muodosta(const QVariant& vastaus, bool vastaavaa, qlonglong alkusaldo,
                                int siirtyma, int raja)
    {
        const QVariantList lista = vastaus.toList();
        QJsonArray kaikki;
        qlonglong saldo = alkusaldo;
        qlonglong debetYhteensa = 0;
        qlonglong kreditYhteensa = 0;

        for(const QVariant& item : lista) {
            const QVariantMap vienti = item.toMap();
            const QVariantMap tosite = vienti.value("tosite").toMap();

            const qlonglong debet = McpApu::sentteina(vienti.value("debet"));
            const qlonglong kredit = McpApu::sentteina(vienti.value("kredit"));
            debetYhteensa += debet;
            kreditYhteensa += kredit;
            saldo += vastaavaa ? (debet - kredit) : (kredit - debet);

            QJsonObject rivi;
            rivi.insert("pvm", pvmTekstina(vienti.value("pvm")));

            const int tositeId = tosite.contains("id") ? tosite.value("id").toInt()
                                                       : vienti.value("tosite").toInt();
            if( tositeId)
                rivi.insert("tosite_id", tositeId);

            const int tunniste = tosite.value("tunniste").toInt();
            if( tunniste) {
                const QDate tositePvm = tosite.value("pvm").toDate().isValid()
                        ? tosite.value("pvm").toDate()
                        : vienti.value("pvm").toDate();
                const QString sarja = tosite.value("sarja").toString();
                rivi.insert("tositetunnus", kp()->tositeTunnus(tunniste, tositePvm, sarja));
            }

            rivi.insert("selite", vienti.value("selite").toString());
            rivi.insert("debet", euroa(debet));
            rivi.insert("kredit", euroa(kredit));
            rivi.insert("saldo", euroa(saldo));

            // Kumppani: {id, nimi} tai pelkkä nimi
            const QVariant kumppaniArvo = vienti.value("kumppani");
            QString kumppani;
            if( kumppaniArvo.typeId() == QMetaType::QVariantMap)
                kumppani = kumppaniArvo.toMap().value("nimi").toString();
            else if( kumppaniArvo.typeId() == QMetaType::QString)
                kumppani = kumppaniArvo.toString();
            if( !kumppani.isEmpty())
                rivi.insert("kumppani", kumppani);

            const int kohdennus = vienti.value("kohdennus").toInt();
            if( kohdennus) {
                rivi.insert("kohdennus", QJsonObject{
                    {"id", kohdennus},
                    {"nimi", McpApu::kohdennuksenNimi(kohdennus)}
                });
            }

            const int alvkoodi = vienti.value("alvkoodi").toInt();
            if( alvkoodi) {
                rivi.insert("alvkoodi", alvkoodi);
                if( vienti.contains("alvprosentti"))
                    rivi.insert("alvprosentti", McpApu::euro(vienti.value("alvprosentti").toDouble()));
            }

            kaikki.append(rivi);
        }

        return QJsonObject{
            {"debet_yhteensa", euroa(debetYhteensa)},
            {"kredit_yhteensa", euroa(kreditYhteensa)},
            {"muutos", euroa(vastaavaa ? debetYhteensa - kreditYhteensa : kreditYhteensa - debetYhteensa)},
            {"viennit", McpApu::sivuta(kaikki, siirtyma, raja)}
        };
    }
};

} // namespace

void rekisteroiSaldoTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new SaldotTyokalu);
    lista.append(new TilinViennitTyokalu);
}
