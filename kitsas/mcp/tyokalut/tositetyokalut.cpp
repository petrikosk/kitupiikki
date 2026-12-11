/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"

#include "db/kirjanpito.h"
#include "db/yhteysmodel.h"
#include "db/tositetyyppimodel.h"
#include "db/tilikausimodel.h"
#include "model/tosite.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QVariantMap>
#include <QVariantList>
#include <QDate>
#include <QDateTime>
#include <QStringList>
#include <QRegularExpression>
#include <QtMath>
#include <cmath>
#include <climits>

#include <algorithm>

namespace {

// ---------------------------------------------------------------------------
// Apufunktiot
// ---------------------------------------------------------------------------

/** Kokonaisluku JSON-arvosta (luku tai numeerinen merkkijono). */
bool kokonaisluku(const QJsonValue& arvo, qlonglong& tulos)
{
    if( arvo.isDouble()) {
        const double d = arvo.toDouble();
        if( d != std::floor(d))
            return false;
        tulos = static_cast<qlonglong>(d);
        return true;
    }
    if( arvo.isString()) {
        bool ok = false;
        tulos = arvo.toString().trimmed().toLongLong(&ok);
        return ok;
    }
    return false;
}

/** Onko parametri annettu (ei puuttuva, null eikä tyhjä merkkijono) */
bool annettu(const QJsonObject& parametrit, const QString& avain)
{
    const QJsonValue arvo = parametrit.value(avain);
    if( arvo.isUndefined() || arvo.isNull())
        return false;
    if( arvo.isString() && arvo.toString().trimmed().isEmpty())
        return false;
    return true;
}

/** Rahasumma euroina: reitit palauttavat summia sekä merkkijonoina että lukuina */
double euroa(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return 0.0;
    return McpApu::sentitEuroiksi(McpApu::sentteina(arvo));
}

/** Päivämäärä ISO-muodossa (reitti voi palauttaa QDate- tai merkkijonoarvon) */
QString pvmTeksti(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return QString();
    const QDate pvm = arvo.toDate();
    if( pvm.isValid())
        return pvm.toString(Qt::ISODate);
    return arvo.toString().left(10);
}

QString tyypinNimi(int koodi)
{
    TositeTyyppiModel* tyypit = kp()->tositeTyypit();
    return tyypit ? tyypit->nimi(koodi) : QString();
}

/** Näytettävä tositetunnus samaan tapaan kuin tositeselauksessa, esim. "12/25" tai "A12/25" */
QString tositeTunnus(const QVariantMap& map)
{
    return kp()->tositeTunnus(map.value("tunniste").toInt(),
                              map.value("pvm").toDate(),
                              map.value("sarja").toString());
}

/** Kumppani voi olla reitin vastauksessa pelkkä nimi tai olio {id, nimi, ...} */
QString kumppaninNimi(const QVariant& kumppani)
{
    if( kumppani.typeId() == QMetaType::QVariantMap)
        return kumppani.toMap().value("nimi").toString();
    return kumppani.toString();
}

QJsonObject kumppaniJson(const QVariant& kumppani)
{
    QJsonObject json;
    if( kumppani.typeId() == QMetaType::QVariantMap) {
        const QVariantMap map = kumppani.toMap();
        if( map.value("id").toInt())
            json.insert("id", map.value("id").toInt());
        if( !map.value("nimi").toString().isEmpty())
            json.insert("nimi", map.value("nimi").toString());
        if( !map.value("alvtunnus").toString().isEmpty())
            json.insert("alvtunnus", map.value("alvtunnus").toString());
    } else if( !kumppani.toString().isEmpty()) {
        json.insert("nimi", kumppani.toString());
    }
    return json;
}

const char* const TILAVAIHTOEHDOT = "kirjanpidossa, luonnokset, saapuneet";

// ---------------------------------------------------------------------------
// tositteet
// ---------------------------------------------------------------------------

class TositteetTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tositteet"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Tositeluettelo auki olevasta kirjanpidosta. Palauttaa tositteet päivämääräjärjestyksessä: "
            "id, tositetunnus (esim. \"12/25\" tai sarjan kanssa \"A12/25\"), tunniste, sarja, pvm, "
            "tyyppi (numero) ja tyyppi_nimi, tila, otsikko, kumppani, summa euroina (vientien debet-summa) "
            "ja liitteiden määrä. Oletuksena haetaan nykyisen tilikauden kirjanpitoon tallennetut tositteet. "
            "Voit rajata aikavälillä, tositetyypillä, kumppanilla ja vapaalla hakusanalla (otsikko, kumppanin "
            "nimi, tositetunnus). Tulos on sivutettu (raja, siirtyma; 'lisaa' kertoo, onko rivejä lisää). "
            "Yksittäisen tositteen viennit ja liitteet saat työkalulla tosite (parametri id).");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"({
            "type": "object",
            "properties": {
                "alkupvm": {"type": "string", "description": "Aikavälin alkupäivä muodossa VVVV-KK-PP. Oletus: nykyisen tilikauden (tai loppupvm:n tilikauden) alkupäivä."},
                "loppupvm": {"type": "string", "description": "Aikavälin loppupäivä muodossa VVVV-KK-PP. Oletus: nykyisen tilikauden (tai alkupvm:n tilikauden) loppupäivä."},
                "tyyppi": {"type": "integer", "description": "Tositetyypin numero, esim. 100 = meno, 200 = tulo, 210 = myyntilasku, 300 = siirto, 400 = tiliote, 500 = palkka. Valinnainen."},
                "kumppani": {"type": "integer", "description": "Kumppanin (asiakas/toimittaja) id. Valinnainen."},
                "haku": {"type": "string", "description": "Vapaa hakuteksti, jota etsitään otsikosta, kumppanin nimestä ja tositetunnuksesta (kirjainkoolla ei väliä, kaikkien sanojen on löydyttävä). Valinnainen."},
                "tila": {"type": "string", "enum": ["kirjanpidossa", "luonnokset", "saapuneet"], "description": "Mitkä tositteet haetaan: kirjanpidossa = kirjanpitoon tallennetut (oletus), luonnokset = keskeneräiset luonnokset, saapuneet = saapuneet/tarkastettavat/hyväksyttävät tositteet."},
                "raja": {"type": "integer", "description": "Palautettavien rivien enimmäismäärä (oletus 100, enintään 1000)."},
                "siirtyma": {"type": "integer", "description": "Montako riviä ohitetaan alusta sivutuksessa (oletus 0)."}
            }
        })");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_SELAUS; }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        // Aikaväli
        QDate alku = McpApu::pvm(parametrit, "alkupvm");
        QDate loppu = McpApu::pvm(parametrit, "loppupvm");
        if( annettu(parametrit, "alkupvm") && !alku.isValid()) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Virheellinen alkupvm '%1'. Anna päivämäärä muodossa VVVV-KK-PP.")
                                             .arg(parametrit.value("alkupvm").toVariant().toString())));
            return;
        }
        if( annettu(parametrit, "loppupvm") && !loppu.isValid()) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Virheellinen loppupvm '%1'. Anna päivämäärä muodossa VVVV-KK-PP.")
                                             .arg(parametrit.value("loppupvm").toVariant().toString())));
            return;
        }
        if( !alku.isValid() || !loppu.isValid()) {
            Tilikausi kausi;
            if( alku.isValid())
                kausi = kp()->tilikausiPaivalle(alku);
            else if( loppu.isValid())
                kausi = kp()->tilikausiPaivalle(loppu);
            else {
                QString virhe;
                if( !McpApu::tilikausi(QJsonObject(), QStringLiteral("tilikausi"), kausi, virhe)) {
                    valmis(McpTulos::epaonnistui(virhe + QStringLiteral(" Anna alkupvm ja loppupvm.")));
                    return;
                }
            }
            if( !kausi.alkaa().isValid()) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Annetulle päivälle ei löydy tilikautta. Anna sekä alkupvm että loppupvm.")));
                return;
            }
            if( !alku.isValid())
                alku = kausi.alkaa();
            if( !loppu.isValid())
                loppu = kausi.paattyy();
        }
        if( alku > loppu) {
            valmis(McpTulos::epaonnistui(QStringLiteral("alkupvm (%1) on loppupvm:n (%2) jälkeen.")
                                             .arg(alku.toString(Qt::ISODate), loppu.toString(Qt::ISODate))));
            return;
        }

        // Tila
        const QString tila = parametrit.value("tila").toString().trimmed().toLower();
        if( !tila.isEmpty() && tila != "kirjanpidossa" && tila != "luonnokset" && tila != "saapuneet") {
            valmis(McpTulos::epaonnistui(QStringLiteral("Tuntematon tila '%1'. Sallitut arvot: %2.")
                                             .arg(tila, QString::fromLatin1(TILAVAIHTOEHDOT))));
            return;
        }

        McpKutsu::Attribuutit attribuutit;
        attribuutit.append(qMakePair(QStringLiteral("alkupvm"), alku.toString(Qt::ISODate)));
        attribuutit.append(qMakePair(QStringLiteral("loppupvm"), loppu.toString(Qt::ISODate)));
        if( tila == "luonnokset")
            attribuutit.append(qMakePair(QStringLiteral("luonnos"), QString()));
        else if( tila == "saapuneet")
            attribuutit.append(qMakePair(QStringLiteral("saapuneet"), QString()));

        // Tyyppi ja kumppani
        if( annettu(parametrit, "tyyppi")) {
            qlonglong tyyppi = 0;
            if( !kokonaisluku(parametrit.value("tyyppi"), tyyppi) || tyyppi < 0) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin tyyppi pitää olla tositetyypin numero (esim. 100 = meno, 200 = tulo).")));
                return;
            }
            attribuutit.append(qMakePair(QStringLiteral("tyyppi"), QString::number(tyyppi)));
        }
        if( annettu(parametrit, "kumppani")) {
            qlonglong kumppani = 0;
            if( !kokonaisluku(parametrit.value("kumppani"), kumppani) || kumppani <= 0) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin kumppani pitää olla kumppanin id (positiivinen kokonaisluku).")));
                return;
            }
            attribuutit.append(qMakePair(QStringLiteral("kumppani"), QString::number(kumppani)));
        }

        const QStringList hakusanat = parametrit.value("haku").toString()
                                          .split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
        const int raja = qMax(1, McpApu::luku(parametrit, "raja", 100, 1000));
        const int siirtyma = McpApu::luku(parametrit, "siirtyma", 0);
        const QString alkuTeksti = alku.toString(Qt::ISODate);
        const QString loppuTeksti = loppu.toString(Qt::ISODate);
        const QString tilaTeksti = tila.isEmpty() ? QStringLiteral("kirjanpidossa") : tila;

        McpKutsu::hae(QStringLiteral("/tositteet"), attribuutit,
            [valmis, hakusanat, raja, siirtyma, alkuTeksti, loppuTeksti, tilaTeksti](const QVariant& vastaus) {
                const QVariantList lista = vastaus.toList();

                QList<QJsonObject> rivit;
                rivit.reserve(lista.size());
                for(const QVariant& item : lista) {
                    const QVariantMap map = item.toMap();
                    const QString tunnus = tositeTunnus(map);
                    const QString otsikko = map.value("otsikko").toString();
                    const QString kumppani = kumppaninNimi(map.value("kumppani"));

                    if( !hakusanat.isEmpty()) {
                        const QString teksti = tunnus + QChar(' ') + otsikko + QChar(' ') + kumppani;
                        bool loytyi = true;
                        for(const QString& sana : hakusanat) {
                            if( !teksti.contains(sana, Qt::CaseInsensitive)) {
                                loytyi = false;
                                break;
                            }
                        }
                        if( !loytyi)
                            continue;
                    }

                    const int tyyppi = map.value("tyyppi").toInt();
                    const int tositeTila = map.value("tila").toInt();
                    QJsonObject rivi;
                    rivi.insert("id", map.value("id").toInt());
                    rivi.insert("tositetunnus", tunnus);
                    rivi.insert("tunniste", map.value("tunniste").toInt());
                    if( !map.value("sarja").toString().isEmpty())
                        rivi.insert("sarja", map.value("sarja").toString());
                    rivi.insert("pvm", pvmTeksti(map.value("pvm")));
                    rivi.insert("tyyppi", tyyppi);
                    rivi.insert("tyyppi_nimi", tyypinNimi(tyyppi));
                    if( map.contains("tila")) {
                        rivi.insert("tila", tositeTila);
                        rivi.insert("tila_nimi", Tosite::tilateksti(tositeTila));
                    }
                    rivi.insert("otsikko", otsikko);
                    if( !kumppani.isEmpty())
                        rivi.insert("kumppani", kumppani);
                    rivi.insert("summa", McpApu::euro(euroa(map.value("summa"))));
                    rivi.insert("liitteita", map.value("liitteita").toInt());
                    rivit.append(rivi);
                }

                // Pilvi ja SQLite järjestävät päivämäärän mukaan; varmistetaan sama järjestys
                std::stable_sort(rivit.begin(), rivit.end(), [](const QJsonObject& a, const QJsonObject& b) {
                    const QString apvm = a.value("pvm").toString();
                    const QString bpvm = b.value("pvm").toString();
                    if( apvm != bpvm)
                        return apvm < bpvm;
                    const QString asarja = a.value("sarja").toString();
                    const QString bsarja = b.value("sarja").toString();
                    if( asarja != bsarja)
                        return asarja < bsarja;
                    return a.value("tunniste").toInt() < b.value("tunniste").toInt();
                });

                QJsonArray kaikki;
                for(const QJsonObject& rivi : rivit)
                    kaikki.append(rivi);

                QJsonObject tulos = McpApu::sivuta(kaikki, siirtyma, raja);
                tulos.insert("alkupvm", alkuTeksti);
                tulos.insert("loppupvm", loppuTeksti);
                tulos.insert("tila", tilaTeksti);
                valmis(McpTulos::ok(tulos));
            },
            [valmis](const QString& virhe) {
                valmis(McpTulos::epaonnistui(virhe));
            });
    }
};

// ---------------------------------------------------------------------------
// tosite
// ---------------------------------------------------------------------------

/** Muuntaa GET /tositteet/{id} -vastauksen tiiviiksi JSON-olioksi */
QJsonObject tositeJson(const QVariantMap& map)
{
    QJsonObject tosite;
    const int tyyppi = map.value("tyyppi").toInt();
    const int tila = map.value("tila").toInt();

    tosite.insert("id", map.value("id").toInt());
    tosite.insert("tositetunnus", tositeTunnus(map));
    tosite.insert("tunniste", map.value("tunniste").toInt());
    if( !map.value("sarja").toString().isEmpty())
        tosite.insert("sarja", map.value("sarja").toString());
    tosite.insert("pvm", pvmTeksti(map.value("pvm")));
    tosite.insert("tyyppi", tyyppi);
    tosite.insert("tyyppi_nimi", tyypinNimi(tyyppi));
    tosite.insert("tila", tila);
    tosite.insert("tila_nimi", Tosite::tilateksti(tila));
    tosite.insert("otsikko", map.value("otsikko").toString());

    const QJsonObject kumppani = kumppaniJson(map.value("kumppani"));
    if( !kumppani.isEmpty())
        tosite.insert("kumppani", kumppani);

    const QString lisatiedot = map.value("info").toString();
    if( !lisatiedot.isEmpty())
        tosite.insert("lisatiedot", lisatiedot);

    // Laskutiedot (laskupvm on SQLitessä aina asetettu, joten se yksin ei tee tositteesta laskua)
    const QVariantMap laskuMap = map.value("lasku").toMap();
    const QString erapvm = pvmTeksti(map.value("erapvm"));
    const QString viite = map.value("viite").toString();
    if( !erapvm.isEmpty() || !viite.isEmpty() || !laskuMap.isEmpty()) {
        QJsonObject lasku;
        const QString laskupvm = pvmTeksti(map.value("laskupvm"));
        if( !laskupvm.isEmpty())
            lasku.insert("laskupvm", laskupvm);
        if( !erapvm.isEmpty())
            lasku.insert("erapvm", erapvm);
        if( !viite.isEmpty())
            lasku.insert("viite", viite);
        if( !laskuMap.value("numero").toString().isEmpty())
            lasku.insert("numero", laskuMap.value("numero").toString());
        tosite.insert("lasku", lasku);
    }

    // Viennit
    QJsonArray viennit;
    const QVariantList vientiLista = map.value("viennit").toList();
    double debetYhteensa = 0.0;
    double kreditYhteensa = 0.0;
    int rivinumero = 0;
    for(const QVariant& item : vientiLista) {
        const QVariantMap vmap = item.toMap();
        rivinumero++;

        QJsonObject vienti;
        vienti.insert("rivi", rivinumero);
        if( vmap.value("id").toInt())
            vienti.insert("id", vmap.value("id").toInt());
        vienti.insert("pvm", pvmTeksti(vmap.value("pvm")));

        const int tili = vmap.value("tili").toInt();
        vienti.insert("tili", tili);
        vienti.insert("tili_nimi", McpApu::tilinNimi(tili));
        vienti.insert("selite", vmap.value("selite").toString());

        const double debet = euroa(vmap.value("debet"));
        const double kredit = euroa(vmap.value("kredit"));
        debetYhteensa += debet;
        kreditYhteensa += kredit;
        vienti.insert("debet", McpApu::euro(debet));
        vienti.insert("kredit", McpApu::euro(kredit));

        const int kohdennus = vmap.value("kohdennus").toInt();
        vienti.insert("kohdennus", kohdennus);
        vienti.insert("kohdennus_nimi", McpApu::kohdennuksenNimi(kohdennus));

        const QVariantList merkkaukset = vmap.value("merkkaukset").toList();
        if( !merkkaukset.isEmpty()) {
            QJsonArray marray;
            for(const QVariant& m : merkkaukset) {
                const int mid = m.typeId() == QMetaType::QVariantMap ? m.toMap().value("id").toInt() : m.toInt();
                if( !mid)
                    continue;
                marray.append(QJsonObject{{"id", mid}, {"nimi", McpApu::kohdennuksenNimi(mid)}});
            }
            if( !marray.isEmpty())
                vienti.insert("merkkaukset", marray);
        }

        const int alvkoodi = vmap.value("alvkoodi").toInt();
        if( alvkoodi) {
            vienti.insert("alvkoodi", alvkoodi);
            vienti.insert("alvprosentti", McpApu::euro(euroa(vmap.value("alvprosentti"))));
        }

        const QJsonObject vkumppani = kumppaniJson(vmap.value("kumppani"));
        if( !vkumppani.isEmpty())
            vienti.insert("kumppani", vkumppani);

        const QVariantMap era = vmap.value("era").toMap();
        if( era.value("id").toInt()) {
            QJsonObject eraJson{{"id", era.value("id").toInt()}};
            if( era.value("tunniste").toInt())
                eraJson.insert("tositetunnus", tositeTunnus(era));
            if( era.contains("saldo"))
                eraJson.insert("saldo", McpApu::euro(euroa(era.value("saldo"))));
            vienti.insert("era", eraJson);
        }
        if( vmap.value("tasaerapoisto").toInt() > 0)
            vienti.insert("poistoaika_kk", vmap.value("tasaerapoisto").toInt());

        const QString jaksoalkaa = pvmTeksti(vmap.value("jaksoalkaa"));
        if( !jaksoalkaa.isEmpty()) {
            vienti.insert("jaksoalkaa", jaksoalkaa);
            const QString jaksoloppuu = pvmTeksti(vmap.value("jaksoloppuu"));
            if( !jaksoloppuu.isEmpty())
                vienti.insert("jaksoloppuu", jaksoloppuu);
        }

        viennit.append(vienti);
    }
    tosite.insert("viennit", viennit);
    tosite.insert("debet_yhteensa", McpApu::euro(debetYhteensa));
    tosite.insert("kredit_yhteensa", McpApu::euro(kreditYhteensa));

    // Liitteet (vain metatiedot, ei sisältöä)
    QJsonArray liitteet;
    for(const QVariant& item : map.value("liitteet").toList()) {
        const QVariantMap lmap = item.toMap();
        QJsonObject liite;
        liite.insert("id", lmap.value("id").toInt());
        liite.insert("nimi", lmap.value("nimi").toString());
        liite.insert("tyyppi", lmap.value("tyyppi").toString());
        const QString rooli = lmap.value("roolinimi").toString();
        if( !rooli.isEmpty())
            liite.insert("rooli", rooli);
        liitteet.append(liite);
    }
    tosite.insert("liitteet", liitteet);

    // Loki tiivistettynä (uusin ensin, enintään 20 merkintää)
    const QVariantList loki = map.value("loki").toList();
    if( !loki.isEmpty()) {
        constexpr int LOKIRAJA = 20;
        QJsonArray lokiJson;
        for(int i = 0; i < loki.size() && i < LOKIRAJA; i++) {
            const QVariantMap lmap = loki.at(i).toMap();
            QJsonObject merkinta;
            const QVariant aikaArvo = lmap.value("aika");
            const QDateTime aika = aikaArvo.toDateTime();
            merkinta.insert("aika", aika.isValid() ? aika.toString(Qt::ISODate) : aikaArvo.toString());
            const int ltila = lmap.value("tila").toInt();
            merkinta.insert("tila", ltila);
            merkinta.insert("tila_nimi", Tosite::tilateksti(ltila));
            const QString kayttaja = lmap.value("nimi").toString();
            if( !kayttaja.isEmpty())
                merkinta.insert("kayttaja", kayttaja);
            lokiJson.append(merkinta);
        }
        tosite.insert("loki", lokiJson);
        tosite.insert("lokimerkintoja", loki.size());
    }

    return tosite;
}

void haeTosite(int id, McpValmis valmis)
{
    McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(id), McpKutsu::Attribuutit(),
        [valmis, id](const QVariant& vastaus) {
            const QVariantMap map = vastaus.toMap();
            if( map.isEmpty() || !map.value("id").toInt()) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Tositetta id:llä %1 ei löytynyt.").arg(id)));
                return;
            }
            valmis(McpTulos::ok(tositeJson(map)));
        },
        [valmis](const QString& virhe) {
            valmis(McpTulos::epaonnistui(virhe));
        });
}

class TositeTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tosite"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Yksittäisen tositteen tiedot: otsikko, pvm, tyyppi, tila, kumppani, lisätiedot, laskutiedot "
            "(laskupvm, erapvm, viite, numero) jos kyseessä on lasku, viennit (rivi, pvm, tili ja tilin nimi, "
            "selite, debet, kredit euroina, kohdennus ja sen nimi, alv-koodi ja -prosentti, kumppani, tase-erä), "
            "liitteiden metatiedot (id, nimi, tyyppi; ei sisältöä) sekä tiivistetty muutosloki. "
            "Anna joko id (tositteet-työkalun palauttama) tai tunniste (tositenumero) ja tarvittaessa "
            "sarja sekä tilikausi (oletus nykyinen tilikausi).");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"({
            "type": "object",
            "properties": {
                "id": {"type": "integer", "description": "Tositteen id (esim. tositteet-työkalun palauttama id). Jos annettu, muita parametreja ei tarvita."},
                "tunniste": {"type": "integer", "description": "Tositteen numero tilikauden sisällä (tositetunnuksen numero-osa, esim. tunnuksesta \"A12/25\" luku 12). Käytetään, jos id:tä ei anneta."},
                "sarja": {"type": "string", "description": "Tositesarja (tositetunnuksen kirjainosa, esim. \"A\"). Valinnainen; tarvitaan, jos samalla tunnisteella on tositteita useassa sarjassa."},
                "tilikausi": {"type": "string", "description": "Tilikausi, josta tunnistetta haetaan: tilikauden alkupäivä tai mikä tahansa kauden päivä muodossa VVVV-KK-PP, tai vuosi (VVVV). Oletus: nykyinen tilikausi."}
            }
        })");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_SELAUS; }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        if( annettu(parametrit, "id")) {
            qlonglong id = 0;
            if( !kokonaisluku(parametrit.value("id"), id) || id <= 0 || id > INT_MAX) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin id pitää olla tositteen id (positiivinen kokonaisluku).")));
                return;
            }
            haeTosite(static_cast<int>(id), valmis);
            return;
        }

        if( !annettu(parametrit, "tunniste")) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Anna joko tositteen id tai tunniste (ja tarvittaessa sarja ja tilikausi).")));
            return;
        }

        qlonglong tunniste = 0;
        if( !kokonaisluku(parametrit.value("tunniste"), tunniste) || tunniste <= 0 || tunniste > INT_MAX) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin tunniste pitää olla tositteen numero (positiivinen kokonaisluku). "
                                                        "Sarja annetaan erikseen parametrilla sarja.")));
            return;
        }

        Tilikausi kausi;
        QString virhe;
        if( !McpApu::tilikausi(parametrit, QStringLiteral("tilikausi"), kausi, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }

        const bool sarjaAnnettu = parametrit.contains("sarja") && !parametrit.value("sarja").isNull();
        const QString sarja = parametrit.value("sarja").toString().trimmed();
        const int haettava = static_cast<int>(tunniste);
        const QString kausiTeksti = QStringLiteral("%1 – %2")
                                        .arg(kausi.alkaa().toString(Qt::ISODate), kausi.paattyy().toString(Qt::ISODate));

        McpKutsu::Attribuutit attribuutit;
        attribuutit.append(qMakePair(QStringLiteral("alkupvm"), kausi.alkaa().toString(Qt::ISODate)));
        attribuutit.append(qMakePair(QStringLiteral("loppupvm"), kausi.paattyy().toString(Qt::ISODate)));

        McpKutsu::hae(QStringLiteral("/tositteet"), attribuutit,
            [valmis, haettava, sarja, sarjaAnnettu, kausiTeksti](const QVariant& vastaus) {
                QList<QVariantMap> osumat;
                for(const QVariant& item : vastaus.toList()) {
                    const QVariantMap map = item.toMap();
                    if( map.value("tunniste").toInt() != haettava)
                        continue;
                    if( sarjaAnnettu && map.value("sarja").toString().compare(sarja, Qt::CaseInsensitive) != 0)
                        continue;
                    osumat.append(map);
                }

                if( osumat.isEmpty()) {
                    valmis(McpTulos::epaonnistui(
                        sarjaAnnettu && !sarja.isEmpty()
                            ? QStringLiteral("Tositetta %1%2 ei löytynyt tilikaudelta %3.").arg(sarja).arg(haettava).arg(kausiTeksti)
                            : QStringLiteral("Tositetta numero %1 ei löytynyt tilikaudelta %2.").arg(haettava).arg(kausiTeksti)));
                    return;
                }
                if( osumat.size() > 1) {
                    QStringList tunnukset;
                    for(const QVariantMap& map : osumat)
                        tunnukset.append(QStringLiteral("%1 (id %2, sarja '%3')")
                                             .arg(tositeTunnus(map))
                                             .arg(map.value("id").toInt())
                                             .arg(map.value("sarja").toString()));
                    valmis(McpTulos::epaonnistui(
                        QStringLiteral("Tunnisteella %1 löytyi useita tositteita: %2. Tarkenna parametrilla sarja tai käytä id:tä.")
                            .arg(haettava).arg(tunnukset.join(QStringLiteral(", ")))));
                    return;
                }
                haeTosite(osumat.first().value("id").toInt(), valmis);
            },
            [valmis](const QString& virhe) {
                valmis(McpTulos::epaonnistui(virhe));
            });
    }
};

} // namespace

void rekisteroiTositeTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new TositteetTyokalu);
    lista.append(new TositeTyokalu);
}
