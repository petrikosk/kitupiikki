/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Tiliotteen lukutyökalu:
 *   tiliote   GET /tositteet/{id}  (tiliotetosite: pankkitilin viennit vastavienteineen)
 *             GET /tositteet?tyyppi=400&alkupvm&loppupvm[&luonnos]  (tiliotteen haku tilillä ja jaksolla)
 *             GET /viennit?tili&alkupvm&loppupvm&vastatilit          ("harmaat rivit")
 *             GET /saldot?tili&pvm&tase[&alkusaldot]                 (pankkitilin alku- ja loppusaldo)
 *             GET /erat?tili=N  (avoimet erät tase-erittelyä käyttäviltä tileiltä)
 *             GET /myyntilaskut?avoin, /ostolaskut?avoin (laskujen viitteet ja numerot erille)
 *
 * Tiliotteen rakenne (apuri/tiliote/tiliotemodel.cpp, tiliotekirjausrivi.cpp):
 *   Tosite::TILIOTE-data ("tiliote") = {tili, alkupvm, loppupvm}. Viennit tallennetaan riveittäin:
 *   ensin pankkitilin vienti (tyyppi = X + VASTAKIRJAUS, debet = rivin summa, + tilille / − tililtä),
 *   sitten vastaviennit (tyyppi X + KIRJAUS), ALV-viennit ja täydennysviennit. Uusi rivi alkaa, kun
 *   vienti on pankkitilillä eikä ole tyyppiä KIRJAUS, tai tyyppi on VASTAKIRJAUS (TilioteModel::lataa).
 *   Rivin tunniste on pankkiviennin id (pankkivienti_id); 'rivi' on järjestysnumero 1..n tallennetussa
 *   vientijärjestyksessä.
 *   Harmaat rivit = pankkitilin muut kirjaukset samalta jaksolta (muut tositteet). Kitsas piilottaa
 *   tiliotteen rivin, jos harmaa rivi vastaa sitä (arkistotunnus tai pvm + summa), ks. peitaHarmailla.
 *
 * Reittien vastausmuodot (sqlite/routes/eraroute.cpp, myyntilaskutroute.cpp, ostolaskutroute.cpp):
 *   /erat -> [ {id, tili, avoin, selite, pvm, tunniste, sarja, kumppani:{id,nimi}} ]
 *            avoin: 1-alkuisilla tileillä debet − kredit, muilla kredit − debet.
 *   /myyntilaskut?avoin -> [ {tosite, pvm, erapvm, viite, summa, avoin, asiakas, asiakasid, eraid, tili, numero, ...} ]
 *   /ostolaskut?avoin   -> [ {tosite, viite, pvm, erapvm, summa, avoin, toimittaja, toimittajaid, eraid, tili, ...} ]
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"

#include "db/kirjanpito.h"
#include "db/yhteysmodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tilityyppimodel.h"
#include "db/asetusmodel.h"
#include "db/tositetyyppimodel.h"
#include "model/tosite.h"
#include "model/tositevienti.h"
#include "laskutus/iban.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QVariantMap>
#include <QVariantList>
#include <QStringList>
#include <QRegularExpression>
#include <QMap>
#include <QHash>
#include <QSet>
#include <QDate>

#include <algorithm>
#include <cmath>
#include <climits>
#include <cstdlib>
#include <functional>
#include <memory>

namespace {

// ---------------------------------------------------------------------------
// Rajat
// ---------------------------------------------------------------------------

constexpr int EHDOTUKSIA_OLETUS = 3;
constexpr int EHDOTUKSIA_MAKSIMI = 10;
constexpr int RIVIT_OLETUS = 300;
constexpr int RIVIT_MAKSIMI = 2000;
constexpr int HARMAAT_MAKSIMI = 1000;
constexpr int EHDOKASTOSITTEITA_MAKSIMI = 30;
constexpr int ERATILEJA_MAKSIMI = 80;
/** Tiliotetositteen pvm on tavallisesti jakson lopussa tai vähän sen jälkeen */
constexpr int TOSITEPVM_LISAPAIVAT = 45;

// ---------------------------------------------------------------------------
// Apufunktiot
// ---------------------------------------------------------------------------

bool annettu(const QJsonObject& parametrit, const QString& avain)
{
    const QJsonValue arvo = parametrit.value(avain);
    if( arvo.isUndefined() || arvo.isNull())
        return false;
    if( arvo.isString() && arvo.toString().trimmed().isEmpty())
        return false;
    return true;
}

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

QString pvmTeksti(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return QString();
    const QDate pvm = arvo.toDate();
    if( pvm.isValid())
        return pvm.toString(Qt::ISODate);
    return arvo.toString().left(10);
}

QDate pvmArvo(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return QDate();
    const QDate pvm = arvo.toDate();
    if( pvm.isValid())
        return pvm;
    return QDate::fromString(arvo.toString().left(10), Qt::ISODate);
}

double euroa(qlonglong sentit)
{
    return McpApu::sentitEuroiksi(sentit);
}

QString euroTeksti(qlonglong sentit)
{
    return QString::number(sentit / 100.0, 'f', 2);
}

QString tositeTunnus(int tunniste, const QVariant& pvm, const QString& sarja)
{
    if( !tunniste)
        return QString();
    return kp()->tositeTunnus(tunniste, pvmArvo(pvm), sarja);
}

QString tyypinNimi(int koodi)
{
    TositeTyyppiModel* tyypit = kp()->tositeTyypit();
    return tyypit ? tyypit->nimi(koodi) : QString();
}

/** Kumppani reitin vastauksesta: olio {id, nimi} tai pelkkä nimi */
void kumppaniTiedot(const QVariant& arvo, int& id, QString& nimi)
{
    id = 0;
    nimi.clear();
    if( arvo.typeId() == QMetaType::QVariantMap) {
        const QVariantMap map = arvo.toMap();
        id = map.value("id").toInt();
        nimi = map.value("nimi").toString();
    } else {
        nimi = arvo.toString();
    }
}

QJsonObject kumppaniJson(int id, const QString& nimi)
{
    QJsonObject json;
    if( id)
        json.insert("id", id);
    if( !nimi.isEmpty())
        json.insert("nimi", nimi);
    return json;
}

/** 1-alkuisilla (vastaavaa) tileillä erän avoin = debet − kredit, muilla kredit − debet */
bool vastaavaaPuoli(int tili)
{
    return QString::number(tili).startsWith(QChar('1'));
}

/** Viitenumeron vertailumuoto: vain merkit, ilman RF-tarkistetta ja etunollia */
QString normalisoiViite(const QString& viite)
{
    static const QRegularExpression eiMerkki(QStringLiteral("[^0-9A-Z]"));
    QString v = viite.toUpper();
    v.remove(eiMerkki);
    if( v.startsWith(QStringLiteral("RF")) && v.length() > 4)
        v = v.mid(4);
    while( v.startsWith(QChar('0')))
        v.remove(0, 1);
    return v;
}

/** Nimen sanat vertailua varten (pienet kirjaimet, yhtiömuodot pois) */
QStringList nimenSanat(const QString& nimi)
{
    static const QRegularExpression erotin(QStringLiteral("[^\\w]+"), QRegularExpression::UseUnicodePropertiesOption);
    static const QSet<QString> yhtiomuodot = {
        "oy", "oyj", "ab", "abp", "ky", "tmi", "ry", "ltd", "inc", "gmbh", "as", "ay", "osk", "sr", "co"
    };
    QStringList sanat;
    for(const QString& sana : nimi.toLower().split(erotin, Qt::SkipEmptyParts)) {
        if( !yhtiomuodot.contains(sana))
            sanat.append(sana);
    }
    return sanat;
}

/**
 * Kumppanin nimien vastaavuus: 2 = sama nimi (tai toinen sisältää toisen),
 * 1 = yhteinen vähintään 4-merkkinen sana, 0 = ei vastaavuutta.
 */
int nimiVastaa(const QStringList& as, const QStringList& bs)
{
    if( as.isEmpty() || bs.isEmpty())
        return 0;
    const QString aj = as.join(QChar(' '));
    const QString bj = bs.join(QChar(' '));
    if( aj == bj)
        return 2;
    if( (aj.length() >= 5 && bj.contains(aj)) || (bj.length() >= 5 && aj.contains(bj)))
        return 2;
    // Sama sanajoukko eri järjestyksessä (esim. "MEIKALAINEN MATTI" / "Matti Meikalainen")
    QSet<QString> aSet(as.begin(), as.end());
    QSet<QString> bSet(bs.begin(), bs.end());
    if( aSet == bSet)
        return 2;
    for(const QString& sana : as) {
        if( sana.length() >= 4 && bSet.contains(sana))
            return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Rinnakkaiset haut, joissa osa saa epäonnistua
// ---------------------------------------------------------------------------

struct Haku {
    QString polku;
    McpKutsu::Attribuutit attribuutit;
    bool pakollinen = true;
    QString kuvaus;
};

using HakuValmis = std::function<void(const QList<QVariant>&, const QStringList&)>;

/**
 * Hakee kaikki rinnakkain. Pakollisen haun virhe päättää koko haun; valinnaisen
 * haun virhe kirjataan varoitukseksi ja tulokseksi tulee tyhjä QVariant.
 */
void haeKaikki(const QList<Haku>& haut, HakuValmis ok, McpKutsu::Virhe virhe)
{
    auto varoitukset = std::make_shared<QStringList>();
    McpKokoaja* kokoaja = new McpKokoaja(haut.size(),
        [ok, varoitukset](const QList<QVariant>& tulokset) { ok(tulokset, *varoitukset); },
        virhe);
    for(int i = 0; i < haut.size(); i++) {
        const Haku& haku = haut.at(i);
        McpKutsu::Ok okFn = kokoaja->okIndeksille(i);
        if( haku.pakollinen) {
            McpKutsu::hae(haku.polku, haku.attribuutit, okFn, kokoaja->virheFunktio());
        } else {
            const QString kuvaus = haku.kuvaus.isEmpty() ? haku.polku : haku.kuvaus;
            McpKutsu::hae(haku.polku, haku.attribuutit, okFn,
                [okFn, varoitukset, kuvaus](const QString& e) {
                    varoitukset->append(QStringLiteral("%1 epäonnistui: %2").arg(kuvaus, e));
                    okFn(QVariant());
                });
        }
    }
}

// ---------------------------------------------------------------------------
// Tiliotteen jäsennys
// ---------------------------------------------------------------------------

struct Vastavienti {
    int id = 0;
    int tili = 0;
    QString selite;
    qlonglong debet = 0;
    qlonglong kredit = 0;
    int kohdennus = 0;
    int alvkoodi = 0;
    double alvprosentti = 0.0;
    int eraId = 0;
    QVariantMap era;
    int kumppaniId = 0;
    QString kumppaniNimi;
};

struct TilioteRivi {
    int numero = 0;
    int pankkiId = 0;
    bool pankkivienti = false;
    QDate pvm;
    qlonglong summa = 0;          // + tilille, − tililtä
    QString saajaMaksaja;
    int kumppaniId = 0;
    QString viite;
    QString arkistotunnus;
    QString selite;
    QDate ostopvm;
    QList<Vastavienti> vastaviennit;

    bool kohdistettu = true;
    QStringList syyt;
    int harmaaVientiId = 0;       // vastaava kirjaus muualla (Kitsas piilottaa rivin)
    int harmaaTositeId = 0;
    QString harmaaTunnus;
};

struct Harmaa {
    int vientiId = 0;
    QDate pvm;
    qlonglong summa = 0;
    QString selite;
    QString arkistotunnus;
    int tositeId = 0;
    QString tositeTunnus;
    int tositeTyyppi = 0;
    int kumppaniId = 0;
    QString kumppaniNimi;
    QVariantList vastatilit;
    int eraId = 0;
    int vastaaRivia = 0;
};

struct AvoinEra {
    int id = 0;
    int tili = 0;
    qlonglong avoin = 0;
    QDate pvm;
    QString tunnus;
    QString selite;
    int kumppaniId = 0;
    QString kumppaniNimi;
    QStringList kumppaniSanat;
    QString viite;
    QString viiteNorm;
    QString numero;
    QDate erapvm;
    int laskuTositeId = 0;
};

QList<TilioteRivi> jasennaRivit(const QVariantList& viennit, int pankkitili)
{
    QList<QList<QVariantMap>> ryhmat;
    QList<QVariantMap> nykyinen;
    for(const QVariant& item : viennit) {
        const QVariantMap v = item.toMap();
        const int tili = v.value("tili").toInt();
        const int tyyppi = v.value("tyyppi").toInt();
        const bool alkaa = (tili == pankkitili && tili && tyyppi % 100 != TositeVienti::KIRJAUS)
                           || tyyppi % 100 == TositeVienti::VASTAKIRJAUS;
        if( alkaa && !nykyinen.isEmpty()) {
            ryhmat.append(nykyinen);
            nykyinen.clear();
        }
        nykyinen.append(v);
    }
    if( !nykyinen.isEmpty())
        ryhmat.append(nykyinen);

    QList<TilioteRivi> rivit;
    int numero = 0;
    for(const QList<QVariantMap>& ryhma : ryhmat) {
        TilioteRivi rivi;
        rivi.numero = ++numero;
        int pankkiIndeksi = -1;
        for(int i = 0; i < ryhma.size(); i++) {
            const QVariantMap& v = ryhma.at(i);
            const int tyyppi = v.value("tyyppi").toInt();
            if( tyyppi % 100 == TositeVienti::VASTAKIRJAUS || (!tyyppi && v.value("tili").toInt() == pankkitili)) {
                pankkiIndeksi = i;
                break;
            }
        }
        for(int i = 0; i < ryhma.size(); i++) {
            const QVariantMap& v = ryhma.at(i);
            const qlonglong debet = McpApu::sentteina(v.value("debet"));
            const qlonglong kredit = McpApu::sentteina(v.value("kredit"));
            int kId = 0;
            QString kNimi;
            kumppaniTiedot(v.value("kumppani"), kId, kNimi);
            if( i == pankkiIndeksi) {
                rivi.pankkivienti = true;
                rivi.pankkiId = v.value("id").toInt();
                rivi.pvm = pvmArvo(v.value("pvm"));
                rivi.summa = debet - kredit;
                rivi.saajaMaksaja = kNimi;
                rivi.kumppaniId = kId;
                rivi.viite = v.value("viite").toString();
                rivi.arkistotunnus = v.value("arkistotunnus").toString();
                rivi.selite = v.value("selite").toString();
                rivi.ostopvm = pvmArvo(v.value("ostopvm"));
                continue;
            }
            Vastavienti vv;
            vv.id = v.value("id").toInt();
            vv.tili = v.value("tili").toInt();
            vv.selite = v.value("selite").toString();
            vv.debet = debet;
            vv.kredit = kredit;
            vv.kohdennus = v.value("kohdennus").toInt();
            vv.alvkoodi = v.value("alvkoodi").toInt();
            vv.alvprosentti = v.value("alvprosentti").toDouble();
            vv.era = v.value("era").toMap();
            vv.eraId = vv.era.value("id").toInt();
            vv.kumppaniId = kId;
            vv.kumppaniNimi = kNimi;
            rivi.vastaviennit.append(vv);
        }
        if( !rivi.pankkivienti) {
            // Ei pankkitilin vientiä: summa vastavienneistä (kredit − debet)
            qlonglong summa = 0;
            for(const Vastavienti& vv : rivi.vastaviennit)
                summa += vv.kredit - vv.debet;
            rivi.summa = summa;
            if( !ryhma.isEmpty()) {
                rivi.pvm = pvmArvo(ryhma.first().value("pvm"));
                rivi.selite = ryhma.first().value("selite").toString();
            }
        }
        rivit.append(rivi);
    }
    return rivit;
}

/** Odottavien (selvittely-) tilien joukko: tiliotteen tuonnin oletustilit ja selvittelytilit */
QSet<int> odottavatTilit()
{
    QSet<int> tilit;
    AsetusModel* asetukset = kp()->asetukset();
    if( asetukset) {
        if( asetukset->onko("TilioteTuloKaytossa") && asetukset->luku("TilioteTulotili"))
            tilit.insert(asetukset->luku("TilioteTulotili"));
        if( asetukset->onko("TilioteMenoKaytossa") && asetukset->luku("TilioteMenotili"))
            tilit.insert(asetukset->luku("TilioteMenotili"));
        if( asetukset->onko("TiliotePankkikorttitiliKaytossa") && asetukset->luku("TiliotePankkikorttitili"))
            tilit.insert(asetukset->luku("TiliotePankkikorttitili"));
    }
    TiliModel* malli = kp()->tilit();
    for(int i = 0; i < malli->rowCount(); i++) {
        const Tili* tili = malli->tiliPIndeksilla(i);
        if( !tili || tili->otsikkotaso() != 0 || !tili->numero())
            continue;
        const QString nimi = tili->nimi().toLower();
        if( nimi.contains(QStringLiteral("selvittely")) || nimi.contains(QStringLiteral("odottav")))
            tilit.insert(tili->numero());
    }
    return tilit;
}

void paataTila(TilioteRivi& rivi, int pankkitili, const QSet<int>& odottavat)
{
    rivi.syyt.clear();
    bool vastaviennit = false;
    for(const Vastavienti& vv : rivi.vastaviennit) {
        if( !vv.tili || vv.tili == pankkitili)
            continue;
        vastaviennit = true;
        const Tili* tili = kp()->tilit()->tili(vv.tili);
        if( !tili) {
            const QString syy = QStringLiteral("tuntematon_tili");
            if( !rivi.syyt.contains(syy)) rivi.syyt.append(syy);
            continue;
        }
        if( odottavat.contains(vv.tili)) {
            const QString syy = QStringLiteral("odottavien_tilillä");
            if( !rivi.syyt.contains(syy)) rivi.syyt.append(syy);
        }
        if( tili->onko(TiliLaji::TASE) && tili->eritellaankoTase() && vv.eraId == 0) {
            const QString syy = QStringLiteral("erittelemätön");
            if( !rivi.syyt.contains(syy)) rivi.syyt.append(syy);
        }
    }
    if( !vastaviennit)
        rivi.syyt.prepend(QStringLiteral("vastavienti_puuttuu"));
    if( !rivi.pankkivienti)
        rivi.syyt.append(QStringLiteral("pankkivienti_puuttuu"));
    rivi.kohdistettu = rivi.syyt.isEmpty();
}

/** Kitsaksen peitaHarmailla-logiikka: harmaa rivi vastaa tiliotteen riviä */
void yhdistaHarmaat(QList<TilioteRivi>& rivit, QList<Harmaa>& harmaat)
{
    QSet<int> kaytetyt;   // rivi-indeksit
    for(Harmaa& h : harmaat) {
        int osuma = -1;
        if( !h.arkistotunnus.isEmpty()) {
            for(int i = 0; i < rivit.size(); i++) {
                if( !kaytetyt.contains(i) && rivit.at(i).arkistotunnus == h.arkistotunnus) {
                    osuma = i;
                    break;
                }
            }
        }
        if( osuma < 0) {
            QList<int> sopivat;
            for(int i = 0; i < rivit.size(); i++) {
                const TilioteRivi& r = rivit.at(i);
                if( !kaytetyt.contains(i) && r.pvm == h.pvm && r.summa == h.summa)
                    sopivat.append(i);
            }
            if( sopivat.size() == 1) {
                osuma = sopivat.first();
            } else if( sopivat.size() > 1) {
                QList<int> kumppanilla;
                for(int i : sopivat)
                    if( h.kumppaniId && rivit.at(i).kumppaniId == h.kumppaniId)
                        kumppanilla.append(i);
                if( kumppanilla.size() == 1) {
                    osuma = kumppanilla.first();
                } else {
                    QList<int> selitteella;
                    for(int i : sopivat)
                        if( rivit.at(i).selite.toLower() == h.selite.toLower())
                            selitteella.append(i);
                    if( selitteella.size() == 1)
                        osuma = selitteella.first();
                }
            }
        }
        if( osuma >= 0) {
            kaytetyt.insert(osuma);
            rivit[osuma].harmaaVientiId = h.vientiId;
            rivit[osuma].harmaaTositeId = h.tositeId;
            rivit[osuma].harmaaTunnus = h.tositeTunnus;
            h.vastaaRivia = rivit.at(osuma).numero;
        }
    }
}

// ---------------------------------------------------------------------------
// Kohdistusehdotukset
// ---------------------------------------------------------------------------

struct Ehdotus {
    const AvoinEra* era = nullptr;
    int pisteet = 0;
    bool summa = false;
    bool viite = false;
    bool numero = false;
    int kumppani = 0;
    bool osasuoritus = false;
    QStringList perustelut;
    QString luottamus;
    qlonglong paivia = 0;
};

QList<Ehdotus> ehdotuksetRiville(const TilioteRivi& rivi, const QList<AvoinEra>& erat, int maara)
{
    QList<Ehdotus> ehdokkaat;
    if( !rivi.summa)
        return ehdokkaat;

    const QString riviViite = normalisoiViite(rivi.viite);
    static const QRegularExpression sanaErotin(QStringLiteral("[^0-9A-Za-z]+"));
    QSet<QString> riviSanat;
    for(const QString& sana : (rivi.selite + QChar(' ') + rivi.viite).split(sanaErotin, Qt::SkipEmptyParts))
        riviSanat.insert(sana.toUpper());
    const QStringList saajaSanat = nimenSanat(rivi.saajaMaksaja);
    QSet<int> erittelemattomatTilit;
    for(const Vastavienti& vv : rivi.vastaviennit)
        if( vv.tili && !vv.eraId)
            erittelemattomatTilit.insert(vv.tili);

    for(const AvoinEra& era : erat) {
        if( !era.avoin)
            continue;
        // Summa, jolla rivi sulkisi erän: vastavienti on kredit-puolella, kun rivin summa on +
        const qlonglong sulkeva = vastaavaaPuoli(era.tili) ? rivi.summa : -rivi.summa;
        Ehdotus e;
        e.era = &era;
        e.summa = era.avoin == sulkeva;
        e.osasuoritus = !e.summa && ((era.avoin > 0) == (sulkeva > 0)) && std::llabs(sulkeva) < std::llabs(era.avoin);
        e.viite = !riviViite.isEmpty() && riviViite.length() >= 3 && riviViite == era.viiteNorm;
        const QString numero = era.numero.trimmed().toUpper();
        if( numero.length() >= 3)
            e.numero = riviSanat.contains(numero);
        if( rivi.kumppaniId && era.kumppaniId && rivi.kumppaniId == era.kumppaniId)
            e.kumppani = 2;
        else
            e.kumppani = nimiVastaa(saajaSanat, era.kumppaniSanat);

        const bool samaSuunta = (era.avoin > 0) == (sulkeva > 0);
        const bool mukaan = e.summa || e.viite || e.numero
                            || (e.kumppani >= 1 && e.osasuoritus)
                            || (e.kumppani == 2 && samaSuunta);
        if( !mukaan)
            continue;

        if( e.viite) {
            e.pisteet += 50;
            e.perustelut.append(QStringLiteral("viite täsmää (%1)").arg(era.viite));
        }
        if( e.summa) {
            e.pisteet += 40;
            e.perustelut.append(QStringLiteral("avoin saldo %1 € on sama kuin maksu").arg(euroTeksti(std::llabs(era.avoin))));
        } else if( e.osasuoritus) {
            e.pisteet += 8;
            e.perustelut.append(QStringLiteral("osasuoritus: erää avoinna %1 €, maksu %2 €")
                                    .arg(euroTeksti(std::llabs(era.avoin)), euroTeksti(std::llabs(rivi.summa))));
        } else {
            e.perustelut.append(QStringLiteral("summa ei täsmää: erää avoinna %1 €, maksu %2 €")
                                    .arg(euroTeksti(era.avoin), euroTeksti(sulkeva)));
        }
        if( e.numero) {
            e.pisteet += 25;
            e.perustelut.append(QStringLiteral("laskunumero %1 mainitaan rivin tiedoissa").arg(era.numero));
        }
        if( e.kumppani == 2) {
            e.pisteet += 25;
            e.perustelut.append(rivi.kumppaniId && rivi.kumppaniId == era.kumppaniId
                                    ? QStringLiteral("sama kumppani")
                                    : QStringLiteral("kumppanin nimi vastaa (%1)").arg(era.kumppaniNimi));
        } else if( e.kumppani == 1) {
            e.pisteet += 12;
            e.perustelut.append(QStringLiteral("kumppanin nimi muistuttaa (%1)").arg(era.kumppaniNimi));
        }
        if( erittelemattomatTilit.contains(era.tili)) {
            e.pisteet += 5;
            e.perustelut.append(QStringLiteral("rivi on jo kirjattu erän tilille ilman erää"));
        }
        if( era.pvm.isValid() && rivi.pvm.isValid()) {
            e.paivia = std::llabs(era.pvm.daysTo(rivi.pvm));
            if( era.pvm > rivi.pvm) {
                e.pisteet -= 5;
                e.perustelut.append(QStringLiteral("erä on avattu maksun jälkeen"));
            }
        }
        ehdokkaat.append(e);
    }

    // Yksikäsitteisyys
    int summaOsumia = 0;
    int summaKumppaniOsumia = 0;
    for(const Ehdotus& e : ehdokkaat) {
        if( e.summa) summaOsumia++;
        if( e.summa && e.kumppani == 2) summaKumppaniOsumia++;
    }
    for(Ehdotus& e : ehdokkaat) {
        const bool ainoaSumma = e.summa && summaOsumia == 1;
        const bool ainoaSummaKumppani = e.summa && e.kumppani == 2 && summaKumppaniOsumia == 1;
        if( ainoaSumma) {
            e.pisteet += 5;
            e.perustelut.append(QStringLiteral("ainoa avoin erä tällä summalla"));
        }
        if( (e.viite && e.summa) || (e.numero && e.summa) || ainoaSummaKumppani)
            e.luottamus = QStringLiteral("korkea");
        else if( e.viite || (e.summa && e.kumppani >= 1) || (e.numero && e.kumppani >= 1) || ainoaSumma)
            e.luottamus = QStringLiteral("keskitaso");
        else
            e.luottamus = QStringLiteral("matala");
    }

    std::sort(ehdokkaat.begin(), ehdokkaat.end(), [](const Ehdotus& a, const Ehdotus& b) {
        if( a.pisteet != b.pisteet)
            return a.pisteet > b.pisteet;
        if( a.paivia != b.paivia)
            return a.paivia < b.paivia;
        return a.era->id < b.era->id;
    });
    if( ehdokkaat.size() > maara)
        ehdokkaat = ehdokkaat.mid(0, maara);
    return ehdokkaat;
}

QJsonObject ehdotusJson(const Ehdotus& e)
{
    const AvoinEra& era = *e.era;
    QJsonObject json;
    json.insert("era_id", era.id);
    json.insert("tili", era.tili);
    json.insert("tili_nimi", McpApu::tilinNimi(era.tili));
    json.insert("avoin", euroa(era.avoin));
    if( era.pvm.isValid())
        json.insert("pvm", era.pvm.toString(Qt::ISODate));
    if( !era.tunnus.isEmpty())
        json.insert("tositetunnus", era.tunnus);
    if( era.laskuTositeId)
        json.insert("tosite_id", era.laskuTositeId);
    const QJsonObject kumppani = kumppaniJson(era.kumppaniId, era.kumppaniNimi);
    if( !kumppani.isEmpty())
        json.insert("kumppani", kumppani);
    if( !era.selite.isEmpty())
        json.insert("selite", era.selite);
    if( !era.viite.isEmpty())
        json.insert("viite", era.viite);
    if( !era.numero.isEmpty())
        json.insert("laskunumero", era.numero);
    if( era.erapvm.isValid())
        json.insert("erapvm", era.erapvm.toString(Qt::ISODate));
    json.insert("luottamus", e.luottamus);
    json.insert("perustelu", e.perustelut.join(QStringLiteral("; ")));
    return json;
}

// ---------------------------------------------------------------------------
// Tila ja vaiheet
// ---------------------------------------------------------------------------

struct TilioteTila {
    McpValmis valmis;
    // Parametrit
    bool ehdotukset = true;
    int ehdotuksia = EHDOTUKSIA_OLETUS;
    bool vainKohdistamattomat = false;
    bool harmaat = true;
    int raja = RIVIT_OLETUS;
    int siirtyma = 0;
    // Tiliote
    QVariantMap tosite;           // tyhjä, jos tiliotetositetta ei löytynyt
    int tili = 0;
    QDate alku;
    QDate loppu;
    QJsonArray muutTiliotteet;
    QStringList varoitukset;
};

using TilaPtr = std::shared_ptr<TilioteTila>;

void kokoaTulos(TilaPtr t, const QList<QVariant>& tulokset, const QList<int>& eraTilit);

/** Vaihe 2: rinnakkaiset haut tilin ja jakson perusteella */
void haeAineisto(TilaPtr t)
{
    const QString tiliTeksti = QString::number(t->tili);
    QList<Haku> haut;
    haut.append(Haku{QStringLiteral("/saldot"),
                     {{"tili", tiliTeksti}, {"pvm", t->alku.toString(Qt::ISODate)}, {"tase", QString()}, {"alkusaldot", QString()}},
                     false, QStringLiteral("Alkusaldon haku")});
    haut.append(Haku{QStringLiteral("/saldot"),
                     {{"tili", tiliTeksti}, {"pvm", t->loppu.toString(Qt::ISODate)}, {"tase", QString()}},
                     false, QStringLiteral("Loppusaldon haku")});
    haut.append(Haku{QStringLiteral("/viennit"),
                     {{"tili", tiliTeksti}, {"alkupvm", t->alku.toString(Qt::ISODate)},
                      {"loppupvm", t->loppu.toString(Qt::ISODate)}, {"vastatilit", QString()}},
                     true, QStringLiteral("Pankkitilin vientien haku")});

    QList<int> eraTilit;
    if( t->ehdotukset && !t->tosite.isEmpty()) {
        haut.append(Haku{QStringLiteral("/myyntilaskut"), {{"avoin", QString()}}, false, QStringLiteral("Avointen myyntilaskujen haku")});
        haut.append(Haku{QStringLiteral("/ostolaskut"), {{"avoin", QString()}}, false, QStringLiteral("Avointen ostolaskujen haku")});
        TiliModel* tilit = kp()->tilit();
        for(int i = 0; i < tilit->rowCount(); i++) {
            const Tili* tili = tilit->tiliPIndeksilla(i);
            if( !tili || tili->otsikkotaso() != 0 || !tili->numero() || tili->numero() == t->tili)
                continue;
            if( !tili->onko(TiliLaji::TASE) || !tili->eritellaankoTase())
                continue;
            if( eraTilit.size() >= ERATILEJA_MAKSIMI) {
                t->varoitukset.append(QStringLiteral("Avoimia eriä haettiin vain %1 tililtä.").arg(ERATILEJA_MAKSIMI));
                break;
            }
            eraTilit.append(tili->numero());
            haut.append(Haku{QStringLiteral("/erat"), {{"tili", QString::number(tili->numero())}},
                             false, QStringLiteral("Tilin %1 avoimien erien haku").arg(tili->numero())});
        }
    }

    haeKaikki(haut,
        [t, eraTilit](const QList<QVariant>& tulokset, const QStringList& varoitukset) {
            t->varoitukset.append(varoitukset);
            kokoaTulos(t, tulokset, eraTilit);
        },
        [t](const QString& virhe) {
            t->valmis(McpTulos::epaonnistui(virhe));
        });
}

/** Tiliotetositteen tilin ja jakson selvitys; palauttaa virheen tai tyhjän */
QString asetaTositteesta(TilaPtr t, const QVariantMap& tosite)
{
    t->tosite = tosite;
    const QVariantMap tiliote = tosite.value("tiliote").toMap();
    const QVariantList viennit = tosite.value("viennit").toList();
    int tili = tiliote.value("tili").toInt();
    if( !tili && !viennit.isEmpty()) {
        const int ekaTili = viennit.first().toMap().value("tili").toInt();
        const Tili* t1 = kp()->tilit()->tili(ekaTili);
        if( t1 && t1->onko(TiliLaji::PANKKITILI))
            tili = ekaTili;
    }
    if( !tili && !t->tili)
        return QStringLiteral("Tiliotteen %1 pankkitiliä ei voitu päätellä (tiliote-tiedot puuttuvat). Anna tili, alkupvm ja loppupvm.")
            .arg(tosite.value("id").toInt());
    if( !t->tili) {
        t->tili = tili;
    } else if( tili && tili != t->tili) {
        t->varoitukset.append(QStringLiteral("Tiliotteen tili on %1, mutta parametrina annettiin %2; käytetään tiliotteen tiliä.").arg(tili).arg(t->tili));
        t->tili = tili;
    }

    QDate alku = pvmArvo(tiliote.value("alkupvm"));
    QDate loppu = pvmArvo(tiliote.value("loppupvm"));
    if( !alku.isValid() || !loppu.isValid()) {
        // Jakso vienneistä
        QDate min, max;
        for(const QVariant& item : viennit) {
            const QDate p = pvmArvo(item.toMap().value("pvm"));
            if( !p.isValid()) continue;
            if( !min.isValid() || p < min) min = p;
            if( !max.isValid() || p > max) max = p;
        }
        const QDate tositePvm = pvmArvo(tosite.value("pvm"));
        if( !alku.isValid())
            alku = min.isValid() ? min : tositePvm.addDays(1).addMonths(-1);
        if( !loppu.isValid())
            loppu = max.isValid() ? max : tositePvm;
        t->varoitukset.append(QStringLiteral("Tiliotteelle ei ole tallennettu jaksoa; käytetään jaksoa %1 – %2.")
                                  .arg(alku.toString(Qt::ISODate), loppu.toString(Qt::ISODate)));
    }
    if( !t->alku.isValid())
        t->alku = alku;
    if( !t->loppu.isValid())
        t->loppu = loppu;
    return QString();
}

void kokoaTulos(TilaPtr t, const QList<QVariant>& tulokset, const QList<int>& eraTilit)
{
    const int pankkitili = t->tili;
    const Tili* pankki = kp()->tilit()->tili(pankkitili);
    const int tositeId = t->tosite.value("id").toInt();
    const int tositeTila = t->tosite.value("tila").toInt();
    const QSet<int> odottavat = odottavatTilit();

    QJsonObject tulos;

    // Tosite ja otsake
    if( !t->tosite.isEmpty()) {
        QJsonObject tosite;
        tosite.insert("id", tositeId);
        tosite.insert("tositetunnus", tositeTunnus(t->tosite.value("tunniste").toInt(), t->tosite.value("pvm"),
                                                   t->tosite.value("sarja").toString()));
        tosite.insert("pvm", pvmTeksti(t->tosite.value("pvm")));
        tosite.insert("otsikko", t->tosite.value("otsikko").toString());
        tosite.insert("tyyppi", t->tosite.value("tyyppi").toInt());
        tosite.insert("tila", tositeTila);
        tosite.insert("tila_nimi", Tosite::tilateksti(tositeTila));
        tulos.insert("tosite", tosite);
    } else {
        tulos.insert("tosite", QJsonValue());
    }
    QJsonObject otsake;
    otsake.insert("tili", pankkitili);
    otsake.insert("tili_nimi", pankki ? pankki->nimi() : QString());
    if( pankki) {
        const QString iban = pankki->iban().valeitta();
        if( !iban.isEmpty())
            otsake.insert("iban", iban);
        if( !pankki->onko(TiliLaji::PANKKITILI))
            t->varoitukset.append(QStringLiteral("Tili %1 ei ole pankkitiliksi merkitty tili.").arg(pankkitili));
    } else {
        t->varoitukset.append(QStringLiteral("Tiliä %1 ei löydy tilikartasta.").arg(pankkitili));
    }
    otsake.insert("alkupvm", t->alku.toString(Qt::ISODate));
    otsake.insert("loppupvm", t->loppu.toString(Qt::ISODate));
    tulos.insert("tiliote", otsake);

    // Rivit
    QList<TilioteRivi> rivit = jasennaRivit(t->tosite.value("viennit").toList(), pankkitili);
    for(TilioteRivi& rivi : rivit)
        paataTila(rivi, pankkitili, odottavat);

    // Harmaat rivit
    QList<Harmaa> harmaat;
    for(const QVariant& item : tulokset.value(2).toList()) {
        const QVariantMap v = item.toMap();
        const QVariantMap tmap = v.value("tosite").toMap();
        if( tositeId && tmap.value("id").toInt() == tositeId)
            continue;
        Harmaa h;
        h.vientiId = v.value("id").toInt();
        h.pvm = pvmArvo(v.value("pvm"));
        h.summa = McpApu::sentteina(v.value("debet")) - McpApu::sentteina(v.value("kredit"));
        h.selite = v.value("selite").toString();
        h.arkistotunnus = v.value("arkistotunnus").toString();
        h.tositeId = tmap.value("id").toInt();
        h.tositeTunnus = tositeTunnus(tmap.value("tunniste").toInt(), tmap.value("pvm"), tmap.value("sarja").toString());
        h.tositeTyyppi = tmap.value("tyyppi").toInt();
        kumppaniTiedot(v.value("kumppani"), h.kumppaniId, h.kumppaniNimi);
        h.vastatilit = v.value("vastatilit").toList();
        h.eraId = v.value("era").toMap().value("id").toInt();
        harmaat.append(h);
    }
    yhdistaHarmaat(rivit, harmaat);

    // Saldot
    qlonglong rivitYhteensa = 0;
    qlonglong panot = 0;
    qlonglong otot = 0;
    qlonglong peitetytYhteensa = 0;
    for(const TilioteRivi& rivi : rivit) {
        rivitYhteensa += rivi.summa;
        if( rivi.summa > 0) panot += rivi.summa; else otot -= rivi.summa;
        if( rivi.harmaaVientiId)
            peitetytYhteensa += rivi.summa;
    }
    qlonglong harmaatYhteensa = 0;
    for(const Harmaa& h : harmaat)
        harmaatYhteensa += h.summa;

    QJsonObject saldot;
    const QVariant alkuVastaus = tulokset.value(0);
    const QVariant loppuVastaus = tulokset.value(1);
    const bool alkuOk = alkuVastaus.isValid() && !alkuVastaus.isNull();
    const qlonglong alkusaldo = McpApu::sentteina(alkuVastaus.toMap().value(QString::number(pankkitili)));
    if( alkuOk)
        saldot.insert("alkusaldo", euroa(alkusaldo));
    if( loppuVastaus.isValid() && !loppuVastaus.isNull())
        saldot.insert("loppusaldo_kirjanpidossa", euroa(McpApu::sentteina(loppuVastaus.toMap().value(QString::number(pankkitili)))));
    saldot.insert("tiliotteen_rivit_yhteensa", euroa(rivitYhteensa));
    saldot.insert("panot", euroa(panot));
    saldot.insert("otot", euroa(otot));
    saldot.insert("harmaat_yhteensa", euroa(harmaatYhteensa));
    if( alkuOk) {
        saldot.insert("loppusaldo_laskettu", euroa(alkusaldo + rivitYhteensa - peitetytYhteensa + harmaatYhteensa));
        saldot.insert("huomio", QStringLiteral(
            "loppusaldo_laskettu = alkusaldo + tiliotteen rivit (ilman muualla kirjattuja) + harmaat rivit; vertaa pankin "
            "tiliotteen loppusaldoon. loppusaldo_kirjanpidossa sisältää vain kirjanpitoon tallennetut tositteet."));
    }
    tulos.insert("saldot", saldot);

    // Avoimet erät ehdotuksia varten
    QList<AvoinEra> erat;
    if( t->ehdotukset && !rivit.isEmpty()) {
        // Tämän tiliotteen omat viennit eivät ole ehdokkaita
        QSet<int> omatViennit;
        QHash<int, qlonglong> luonnosVaikutus;
        for(const TilioteRivi& rivi : rivit) {
            if( rivi.pankkiId) omatViennit.insert(rivi.pankkiId);
            for(const Vastavienti& vv : rivi.vastaviennit) {
                omatViennit.insert(vv.id);
                if( tositeTila < Tosite::KIRJANPIDOSSA && vv.eraId > 0) {
                    const qlonglong vaikutus = vastaavaaPuoli(vv.tili) ? vv.debet - vv.kredit : vv.kredit - vv.debet;
                    luonnosVaikutus[vv.eraId] += vaikutus;
                }
            }
        }

        // Laskujen tiedot erän id:n mukaan
        struct LaskuTieto { QString viite; QString numero; QDate erapvm; QDate pvm; int tosite = 0; int tili = 0;
                            qlonglong avoin = 0; int kumppaniId = 0; QString kumppaniNimi; QString selite; QString tunnus; };
        QHash<int, LaskuTieto> laskut;
        for(int lista = 3; lista <= 4; lista++) {
            const bool myynti = lista == 3;
            for(const QVariant& item : tulokset.value(lista).toList()) {
                const QVariantMap m = item.toMap();
                const int eraId = m.value("eraid").toInt();
                if( eraId <= 0)
                    continue;
                LaskuTieto l;
                l.viite = m.value("viite").toString();
                l.numero = m.value("numero").toString();
                if( l.numero == QStringLiteral("0"))
                    l.numero.clear();
                l.erapvm = pvmArvo(m.value("erapvm"));
                l.pvm = pvmArvo(m.value("pvm"));
                l.tosite = m.value("tosite").toInt();
                l.tili = m.value("tili").toInt();
                l.avoin = McpApu::sentteina(m.value("avoin"));
                l.kumppaniId = m.value(myynti ? "asiakasid" : "toimittajaid").toInt();
                l.kumppaniNimi = m.value(myynti ? "asiakas" : "toimittaja").toString();
                l.selite = m.value("selite").toString();
                l.tunnus = tositeTunnus(m.value("tunniste").toInt(), m.value("tositepvm").isValid() ? m.value("tositepvm") : m.value("pvm"),
                                        m.value("sarja").toString());
                if( !laskut.contains(eraId))
                    laskut.insert(eraId, l);
            }
        }

        QSet<int> lisatyt;
        for(int i = 0; i < eraTilit.size(); i++) {
            const int tili = eraTilit.at(i);
            for(const QVariant& item : tulokset.value(5 + i).toList()) {
                const QVariantMap m = item.toMap();
                AvoinEra era;
                era.id = m.value("id").toInt();
                if( era.id <= 0 || omatViennit.contains(era.id) || lisatyt.contains(era.id))
                    continue;
                era.tili = m.value("tili").toInt() ? m.value("tili").toInt() : tili;
                era.avoin = McpApu::sentteina(m.value("avoin")) + luonnosVaikutus.value(era.id);
                era.pvm = pvmArvo(m.value("pvm"));
                era.tunnus = tositeTunnus(m.value("tunniste").toInt(), m.value("pvm"), m.value("sarja").toString());
                era.selite = m.value("selite").toString();
                kumppaniTiedot(m.value("kumppani"), era.kumppaniId, era.kumppaniNimi);
                if( laskut.contains(era.id)) {
                    const LaskuTieto& l = laskut[era.id];
                    era.viite = l.viite;
                    era.numero = l.numero;
                    era.erapvm = l.erapvm;
                    era.laskuTositeId = l.tosite;
                    if( !era.kumppaniId && l.kumppaniId) era.kumppaniId = l.kumppaniId;
                    if( era.kumppaniNimi.isEmpty()) era.kumppaniNimi = l.kumppaniNimi;
                }
                era.viiteNorm = normalisoiViite(era.viite);
                era.kumppaniSanat = nimenSanat(era.kumppaniNimi);
                lisatyt.insert(era.id);
                if( era.avoin)
                    erat.append(era);
            }
        }
        // Laskut, joiden erä ei tullut erälistoilta (esim. tili ei ole erittelytili)
        for(auto it = laskut.constBegin(); it != laskut.constEnd(); ++it) {
            if( lisatyt.contains(it.key()) || omatViennit.contains(it.key()))
                continue;
            const LaskuTieto& l = it.value();
            AvoinEra era;
            era.id = it.key();
            era.tili = l.tili;
            era.avoin = l.avoin + luonnosVaikutus.value(era.id);
            era.pvm = l.pvm;
            era.tunnus = l.tunnus;
            era.selite = l.selite;
            era.kumppaniId = l.kumppaniId;
            era.kumppaniNimi = l.kumppaniNimi;
            era.kumppaniSanat = nimenSanat(l.kumppaniNimi);
            era.viite = l.viite;
            era.viiteNorm = normalisoiViite(l.viite);
            era.numero = l.numero;
            era.erapvm = l.erapvm;
            era.laskuTositeId = l.tosite;
            lisatyt.insert(era.id);
            if( era.avoin && era.tili)
                erat.append(era);
        }
    }

    // Rivien suodatus ja sivutus
    QList<int> valitut;
    for(int i = 0; i < rivit.size(); i++) {
        if( t->vainKohdistamattomat && rivit.at(i).kohdistettu)
            continue;
        valitut.append(i);
    }
    const int loppuIndeksi = std::min(static_cast<int>(valitut.size()), t->siirtyma + t->raja);

    int kohdistettuja = 0;
    int kohdistamattomia = 0;
    int muualla = 0;
    for(const TilioteRivi& rivi : rivit) {
        if( rivi.kohdistettu) kohdistettuja++; else kohdistamattomia++;
        if( rivi.harmaaVientiId) muualla++;
    }

    QJsonArray riviJson;
    QHash<int, QList<int>> korkeatEraittain;     // era_id -> rivinumerot
    QList<QPair<int, QJsonArray>> ehdotusListat; // riviJson-indeksi -> ehdotukset
    int ehdotuksiaYhteensa = 0;
    for(int vi = t->siirtyma; vi < loppuIndeksi; vi++) {
        const TilioteRivi& rivi = rivit.at(valitut.at(vi));
        QJsonObject r;
        r.insert("rivi", rivi.numero);
        r.insert("pvm", rivi.pvm.isValid() ? rivi.pvm.toString(Qt::ISODate) : QString());
        r.insert("summa", euroa(rivi.summa));
        if( !rivi.saajaMaksaja.isEmpty())
            r.insert("saaja_maksaja", rivi.saajaMaksaja);
        if( rivi.kumppaniId)
            r.insert("kumppani_id", rivi.kumppaniId);
        if( !rivi.viite.isEmpty())
            r.insert("viite", rivi.viite);
        if( !rivi.arkistotunnus.isEmpty() && !rivi.arkistotunnus.startsWith(QChar('@')))
            r.insert("arkistotunnus", rivi.arkistotunnus);
        if( !rivi.selite.isEmpty())
            r.insert("selite", rivi.selite);
        if( rivi.ostopvm.isValid())
            r.insert("ostopvm", rivi.ostopvm.toString(Qt::ISODate));
        r.insert("pankkivienti_id", rivi.pankkiId);
        if( rivi.pvm.isValid() && (rivi.pvm < t->alku || rivi.pvm > t->loppu))
            r.insert("jakson_ulkopuolella", true);

        QJsonArray vastat;
        for(const Vastavienti& vv : rivi.vastaviennit) {
            QJsonObject v;
            v.insert("vienti_id", vv.id);
            v.insert("tili", vv.tili);
            v.insert("nimi", McpApu::tilinNimi(vv.tili));
            v.insert("summa", euroa(vv.kredit - vv.debet));
            if( !vv.selite.isEmpty() && vv.selite != rivi.selite)
                v.insert("selite", vv.selite);
            if( vv.eraId) {
                v.insert("era_id", vv.eraId);
                const QString tunnus = tositeTunnus(vv.era.value("tunniste").toInt(), vv.era.value("pvm"), vv.era.value("sarja").toString());
                if( !tunnus.isEmpty())
                    v.insert("era_tositetunnus", tunnus);
            }
            if( vv.kohdennus) {
                v.insert("kohdennus", vv.kohdennus);
                v.insert("kohdennus_nimi", McpApu::kohdennuksenNimi(vv.kohdennus));
            }
            if( vv.alvkoodi) {
                v.insert("alvkoodi", vv.alvkoodi);
                v.insert("alvprosentti", McpApu::euro(vv.alvprosentti));
            }
            if( vv.kumppaniId && vv.kumppaniId != rivi.kumppaniId)
                v.insert("kumppani", kumppaniJson(vv.kumppaniId, vv.kumppaniNimi));
            vastat.append(v);
        }
        r.insert("vastaviennit", vastat);
        r.insert("tila", rivi.kohdistettu ? QStringLiteral("kohdistettu") : QStringLiteral("kohdistamaton"));
        if( !rivi.syyt.isEmpty()) {
            QJsonArray syyt;
            for(const QString& s : rivi.syyt)
                syyt.append(s);
            r.insert("syy", syyt);
        }
        if( rivi.harmaaVientiId) {
            QJsonObject muualla;
            muualla.insert("vienti_id", rivi.harmaaVientiId);
            muualla.insert("tosite_id", rivi.harmaaTositeId);
            if( !rivi.harmaaTunnus.isEmpty())
                muualla.insert("tositetunnus", rivi.harmaaTunnus);
            muualla.insert("huomio", QStringLiteral("Sama tapahtuma on kirjattu pankkitilille myös toisella tositteella "
                                                    "(Kitsas piilottaa tällaisen tiliotteen rivin); älä kohdista sitä toiseen kertaan."));
            r.insert("kirjattu_muualla", muualla);
        }

        if( t->ehdotukset && !rivi.kohdistettu && !rivi.harmaaVientiId) {
            const QList<Ehdotus> ehdotukset = ehdotuksetRiville(rivi, erat, t->ehdotuksia);
            QJsonArray lista;
            for(const Ehdotus& e : ehdotukset) {
                lista.append(ehdotusJson(e));
                if( e.luottamus == QStringLiteral("korkea"))
                    korkeatEraittain[e.era->id].append(rivi.numero);
            }
            ehdotuksiaYhteensa += lista.size();
            ehdotusListat.append(qMakePair(static_cast<int>(riviJson.size()), lista));
        }
        riviJson.append(r);
    }

    // Saman erän korkean luottamuksen ehdotukset usealle riville
    for(const auto& pari : ehdotusListat) {
        QJsonArray lista = pari.second;
        QJsonObject r = riviJson.at(pari.first).toObject();
        for(int i = 0; i < lista.size(); i++) {
            QJsonObject e = lista.at(i).toObject();
            const QList<int> muut = korkeatEraittain.value(e.value("era_id").toInt());
            if( muut.size() > 1) {
                QStringList numerot;
                for(int n : muut)
                    if( n != r.value("rivi").toInt())
                        numerot.append(QString::number(n));
                if( !numerot.isEmpty())
                    e.insert("huomio", QStringLiteral("Samaa erää ehdotetaan myös riveille %1.").arg(numerot.join(QStringLiteral(", "))));
                lista[i] = e;
            }
        }
        r.insert("kohdistusehdotukset", lista);
        riviJson[pari.first] = r;
    }

    tulos.insert("rivit", riviJson);
    tulos.insert("riveja_yhteensa", static_cast<int>(valitut.size()));
    tulos.insert("siirtyma", t->siirtyma);
    tulos.insert("raja", t->raja);
    tulos.insert("lisaa", loppuIndeksi < valitut.size());

    QJsonObject yhteenveto;
    yhteenveto.insert("riveja", static_cast<int>(rivit.size()));
    yhteenveto.insert("kohdistettuja", kohdistettuja);
    yhteenveto.insert("kohdistamattomia", kohdistamattomia);
    yhteenveto.insert("kirjattu_muualla", muualla);
    yhteenveto.insert("harmaita_riveja", static_cast<int>(harmaat.size()));
    if( t->ehdotukset) {
        yhteenveto.insert("avoimia_eria_vertailtu", static_cast<int>(erat.size()));
        yhteenveto.insert("ehdotuksia", ehdotuksiaYhteensa);
    }
    tulos.insert("yhteenveto", yhteenveto);

    // Harmaat rivit
    if( t->harmaat) {
        QJsonArray harmaaJson;
        int n = 0;
        for(const Harmaa& h : harmaat) {
            if( ++n > HARMAAT_MAKSIMI)
                break;
            QJsonObject j;
            j.insert("vienti_id", h.vientiId);
            j.insert("pvm", h.pvm.isValid() ? h.pvm.toString(Qt::ISODate) : QString());
            j.insert("summa", euroa(h.summa));
            if( !h.selite.isEmpty())
                j.insert("selite", h.selite);
            j.insert("tosite_id", h.tositeId);
            if( !h.tositeTunnus.isEmpty())
                j.insert("tositetunnus", h.tositeTunnus);
            if( h.tositeTyyppi) {
                j.insert("tosite_tyyppi", h.tositeTyyppi);
                j.insert("tosite_tyyppi_nimi", tyypinNimi(h.tositeTyyppi));
            }
            const QJsonObject kumppani = kumppaniJson(h.kumppaniId, h.kumppaniNimi);
            if( !kumppani.isEmpty())
                j.insert("kumppani", kumppani);
            if( !h.vastatilit.isEmpty()) {
                QJsonArray vt;
                for(const QVariant& v : h.vastatilit)
                    vt.append(v.toInt());
                j.insert("vastatilit", vt);
            }
            if( !h.arkistotunnus.isEmpty() && !h.arkistotunnus.startsWith(QChar('@')))
                j.insert("arkistotunnus", h.arkistotunnus);
            if( h.vastaaRivia)
                j.insert("vastaa_tiliotteen_rivia", h.vastaaRivia);
            harmaaJson.append(j);
        }
        tulos.insert("harmaat", harmaaJson);
        if( harmaat.size() > HARMAAT_MAKSIMI)
            t->varoitukset.append(QStringLiteral("Harmaista riveistä näytetään %1 ensimmäistä (%2).").arg(HARMAAT_MAKSIMI).arg(harmaat.size()));
    }

    // Liitteet
    QJsonArray liitteet;
    for(const QVariant& item : t->tosite.value("liitteet").toList()) {
        const QVariantMap l = item.toMap();
        QJsonObject j;
        j.insert("liite_id", l.value("id").toInt());
        j.insert("nimi", l.value("nimi").toString());
        j.insert("tyyppi", l.value("tyyppi").toString());
        if( !l.value("roolinimi").toString().isEmpty())
            j.insert("rooli", l.value("roolinimi").toString());
        liitteet.append(j);
    }
    tulos.insert("liitteet", liitteet);

    if( !t->muutTiliotteet.isEmpty())
        tulos.insert("muut_tiliotteet", t->muutTiliotteet);

    if( t->tosite.isEmpty()) {
        t->varoitukset.append(QStringLiteral("Tilille %1 ei löytynyt tiliotetositetta jaksolle %2 – %3. Pankkitilin kirjaukset "
                                             "ovat kentässä harmaat.").arg(pankkitili).arg(t->alku.toString(Qt::ISODate), t->loppu.toString(Qt::ISODate)));
    }
    if( !t->varoitukset.isEmpty()) {
        QJsonArray v;
        for(const QString& s : t->varoitukset)
            v.append(s);
        tulos.insert("varoitukset", v);
    }
    tulos.insert("ohje", QStringLiteral(
        "Rivin summa: + = tilille, − = tililtä. Vastaviennin summa on samalla etumerkillä (kredit − debet). "
        "Kohdistamattomat rivit kohdistetaan työkalulla tiliote_kohdista (pankkivienti_id ja era_id tai tili). "
        "Tiliotteen PDF:n saat luettua työkalulla liite (liite_id). Ehdotukset perustuvat avoimen saldon, viitteen, "
        "laskunumeron ja kumppanin vertailuun; tarkista matalan luottamuksen ehdotukset."));

    t->valmis(McpTulos::ok(tulos));
}

/** Vaihe 1b: tiliotetositteen haku tilillä ja jaksolla */
void etsiTiliote(TilaPtr t)
{
    const QString alku = t->alku.toString(Qt::ISODate);
    const QString loppu = t->loppu.addDays(TOSITEPVM_LISAPAIVAT).toString(Qt::ISODate);
    const QString tyyppi = QString::number(TositeTyyppi::TILIOTE);
    QList<Haku> haut;
    haut.append(Haku{QStringLiteral("/tositteet"), {{"alkupvm", alku}, {"loppupvm", loppu}, {"tyyppi", tyyppi}},
                     true, QStringLiteral("Tiliotteiden haku")});
    haut.append(Haku{QStringLiteral("/tositteet"), {{"alkupvm", alku}, {"loppupvm", loppu}, {"tyyppi", tyyppi}, {"luonnos", QString()}},
                     false, QStringLiteral("Tilioteluonnosten haku")});

    haeKaikki(haut,
        [t](const QList<QVariant>& tulokset, const QStringList& varoitukset) {
            t->varoitukset.append(varoitukset);
            QList<int> idt;
            for(const QVariant& lista : tulokset) {
                for(const QVariant& item : lista.toList()) {
                    const QVariantMap m = item.toMap();
                    const int id = m.value("id").toInt();
                    if( id && m.value("tyyppi").toInt() == TositeTyyppi::TILIOTE && !idt.contains(id))
                        idt.append(id);
                }
            }
            if( idt.size() > EHDOKASTOSITTEITA_MAKSIMI) {
                t->varoitukset.append(QStringLiteral("Jaksolla on %1 tiliotetta; tarkistettiin %2 ensimmäistä.")
                                          .arg(idt.size()).arg(EHDOKASTOSITTEITA_MAKSIMI));
                idt = idt.mid(0, EHDOKASTOSITTEITA_MAKSIMI);
            }
            if( idt.isEmpty()) {
                haeAineisto(t);
                return;
            }
            QList<Haku> tositeHaut;
            for(int id : idt)
                tositeHaut.append(Haku{QStringLiteral("/tositteet/%1").arg(id), {}, false, QStringLiteral("Tositteen %1 haku").arg(id)});
            haeKaikki(tositeHaut,
                [t](const QList<QVariant>& tositteet, const QStringList& varoitukset2) {
                    t->varoitukset.append(varoitukset2);
                    struct Ehdokas { QVariantMap tosite; QDate alku; QDate loppu; int paallekkain = 0; bool tasmalleen = false; };
                    QList<Ehdokas> ehdokkaat;
                    for(const QVariant& v : tositteet) {
                        const QVariantMap m = v.toMap();
                        if( m.isEmpty())
                            continue;
                        const QVariantMap tiliote = m.value("tiliote").toMap();
                        int tili = tiliote.value("tili").toInt();
                        const QVariantList viennit = m.value("viennit").toList();
                        if( !tili && !viennit.isEmpty())
                            tili = viennit.first().toMap().value("tili").toInt();
                        if( tili != t->tili)
                            continue;
                        Ehdokas e;
                        e.tosite = m;
                        e.alku = pvmArvo(tiliote.value("alkupvm"));
                        e.loppu = pvmArvo(tiliote.value("loppupvm"));
                        if( !e.alku.isValid() || !e.loppu.isValid()) {
                            const QDate p = pvmArvo(m.value("pvm"));
                            e.loppu = p;
                            e.alku = p.addDays(1).addMonths(-1);
                        }
                        const QDate a = std::max(e.alku, t->alku);
                        const QDate b = std::min(e.loppu, t->loppu);
                        e.paallekkain = a <= b ? static_cast<int>(a.daysTo(b)) + 1 : 0;
                        e.tasmalleen = e.alku == t->alku && e.loppu == t->loppu;
                        if( e.paallekkain > 0)
                            ehdokkaat.append(e);
                    }
                    if( ehdokkaat.isEmpty()) {
                        haeAineisto(t);
                        return;
                    }
                    std::sort(ehdokkaat.begin(), ehdokkaat.end(), [](const Ehdokas& a, const Ehdokas& b) {
                        if( a.tasmalleen != b.tasmalleen)
                            return a.tasmalleen;
                        if( a.paallekkain != b.paallekkain)
                            return a.paallekkain > b.paallekkain;
                        return a.tosite.value("tila").toInt() > b.tosite.value("tila").toInt();
                    });
                    for(int i = 1; i < ehdokkaat.size(); i++) {
                        const Ehdokas& e = ehdokkaat.at(i);
                        t->muutTiliotteet.append(QJsonObject{
                            {"tosite_id", e.tosite.value("id").toInt()},
                            {"tositetunnus", tositeTunnus(e.tosite.value("tunniste").toInt(), e.tosite.value("pvm"),
                                                          e.tosite.value("sarja").toString())},
                            {"alkupvm", e.alku.toString(Qt::ISODate)},
                            {"loppupvm", e.loppu.toString(Qt::ISODate)},
                            {"tila_nimi", Tosite::tilateksti(e.tosite.value("tila").toInt())}
                        });
                    }
                    if( ehdokkaat.size() > 1)
                        t->varoitukset.append(QStringLiteral("Jaksolle osuu %1 tiliotetta; näytetään parhaiten jaksoon osuva. "
                                                             "Muut ovat kentässä muut_tiliotteet (hae ne tosite_id:llä).").arg(ehdokkaat.size()));
                    const QDate pyydettyAlku = t->alku;
                    const QDate pyydettyLoppu = t->loppu;
                    // Käytetään tiliotteen omaa jaksoa
                    t->alku = QDate();
                    t->loppu = QDate();
                    const QString virhe = asetaTositteesta(t, ehdokkaat.first().tosite);
                    if( !virhe.isEmpty()) {
                        t->valmis(McpTulos::epaonnistui(virhe));
                        return;
                    }
                    if( t->alku != pyydettyAlku || t->loppu != pyydettyLoppu)
                        t->varoitukset.append(QStringLiteral("Tiliotteen jakso on %1 – %2 (pyydetty %3 – %4).")
                                                  .arg(t->alku.toString(Qt::ISODate), t->loppu.toString(Qt::ISODate),
                                                       pyydettyAlku.toString(Qt::ISODate), pyydettyLoppu.toString(Qt::ISODate)));
                    haeAineisto(t);
                },
                [t](const QString& virhe) { t->valmis(McpTulos::epaonnistui(virhe)); });
        },
        [t](const QString& virhe) { t->valmis(McpTulos::epaonnistui(virhe)); });
}

// ---------------------------------------------------------------------------
// tiliote
// ---------------------------------------------------------------------------

class TilioteTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tiliote"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Tiliotteen täsmäytys ja kohdistuksen tila. Anna tosite_id (tiliotetosite, tyyppi 400) TAI tili + alkupvm + "
            "loppupvm (haetaan tilin tiliotetosite jaksolle). Palauttaa otsakkeen (tili, IBAN, jakso), saldot (alkusaldo, "
            "loppusaldo kirjanpidossa, laskettu loppusaldo, panot/otot), tiliotteen rivit {rivi, pvm, summa (+ tilille / − "
            "tililtä), saaja_maksaja, viite, arkistotunnus, selite, pankkivienti_id, vastaviennit[{vienti_id, tili, nimi, "
            "summa, era_id, kohdennus, alvkoodi}], tila: kohdistettu|kohdistamaton ja syy (vastavienti_puuttuu, "
            "odottavien_tilillä, erittelemätön, tuntematon_tili)}, harmaat rivit (pankkitilin muilla tositteilla kirjatut "
            "viennit samalla jaksolla) sekä kohdistamattomille riveille kohdistusehdotukset avoimista eristä "
            "(myyntisaamiset, ostovelat ym.): sama avoin summa, viitenumero, laskunumero tai kumppani; luottamus "
            "korkea/keskitaso/matala ja perustelu. Lisäksi tiliotteen liitteet (liite_id), joiden PDF:n saat työkalulla "
            "liite. Kohdistus tehdään työkalulla tiliote_kohdista.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "tosite_id": {"type": "integer", "description": "Tiliotetositteen id. Jos annettu, muita tunnisteita ei tarvita."},
                "tili": {"type": "integer", "description": "Pankkitilin numero (käytetään, jos tosite_id puuttuu)."},
                "alkupvm": {"type": "string", "description": "Jakson alkupäivä VVVV-KK-PP (tilin kanssa)."},
                "loppupvm": {"type": "string", "description": "Jakson loppupäivä VVVV-KK-PP (tilin kanssa)."},
                "ehdotukset": {"type": "boolean", "description": "Muodostetaanko kohdistusehdotukset kohdistamattomille riveille (oletus true)."},
                "ehdotuksia": {"type": "integer", "description": "Ehdotuksia enintään riviä kohden (oletus 3, enintään 10)."},
                "vain_kohdistamattomat": {"type": "boolean", "description": "Palautetaanko vain kohdistamattomat rivit (oletus false)."},
                "harmaat": {"type": "boolean", "description": "Palautetaanko harmaat rivit eli pankkitilin muualla kirjatut viennit (oletus true)."},
                "raja": {"type": "integer", "description": "Palautettavien rivien enimmäismäärä (oletus 300, enintään 2000)."},
                "siirtyma": {"type": "integer", "description": "Montako riviä ohitetaan alusta (oletus 0)."}
            }
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_SELAUS; }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        TilaPtr t = std::make_shared<TilioteTila>();
        t->valmis = valmis;
        t->ehdotukset = totuus(parametrit, "ehdotukset", true);
        t->vainKohdistamattomat = totuus(parametrit, "vain_kohdistamattomat", false);
        t->harmaat = totuus(parametrit, "harmaat", true);
        t->ehdotuksia = std::clamp<int>(McpApu::luku(parametrit, "ehdotuksia", EHDOTUKSIA_OLETUS, EHDOTUKSIA_MAKSIMI), 1, EHDOTUKSIA_MAKSIMI);
        t->raja = std::clamp<int>(McpApu::luku(parametrit, "raja", RIVIT_OLETUS, RIVIT_MAKSIMI), 1, RIVIT_MAKSIMI);
        t->siirtyma = McpApu::luku(parametrit, "siirtyma", 0);

        if( annettu(parametrit, "tosite_id")) {
            qlonglong id = 0;
            if( !kokonaisluku(parametrit.value("tosite_id"), id) || id <= 0 || id > INT_MAX) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin tosite_id pitää olla tositteen id (positiivinen kokonaisluku).")));
                return;
            }
            const int tositeId = static_cast<int>(id);
            McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(tositeId), McpKutsu::Attribuutit(),
                [t, tositeId](const QVariant& vastaus) {
                    const QVariantMap tosite = vastaus.toMap();
                    if( tosite.isEmpty() || !tosite.value("id").toInt()) {
                        t->valmis(McpTulos::epaonnistui(QStringLiteral("Tositetta id:llä %1 ei löytynyt.").arg(tositeId)));
                        return;
                    }
                    const int tyyppi = tosite.value("tyyppi").toInt();
                    if( tyyppi != TositeTyyppi::TILIOTE && tosite.value("tiliote").toMap().isEmpty()) {
                        t->valmis(McpTulos::epaonnistui(QStringLiteral("Tosite %1 ei ole tiliote (tyyppi %2 %3). Tiliotteet ovat tyyppiä 400; "
                                                                       "voit myös antaa tili, alkupvm ja loppupvm.")
                                                            .arg(tositeId).arg(tyyppi).arg(tyypinNimi(tyyppi))));
                        return;
                    }
                    const QString virhe = asetaTositteesta(t, tosite);
                    if( !virhe.isEmpty()) {
                        t->valmis(McpTulos::epaonnistui(virhe));
                        return;
                    }
                    haeAineisto(t);
                },
                [t](const QString& virhe) {
                    t->valmis(McpTulos::epaonnistui(virhe));
                });
            return;
        }

        if( !annettu(parametrit, "tili")) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Anna tosite_id tai tili, alkupvm ja loppupvm. Tiliotteet löydät "
                                                        "työkalulla tositteet (tyyppi 400).")));
            return;
        }
        qlonglong tili = 0;
        if( !kokonaisluku(parametrit.value("tili"), tili) || tili <= 0 || tili > INT_MAX || !kp()->tilit()->tili(static_cast<int>(tili))) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Tiliä '%1' ei löydy tilikartasta.")
                                             .arg(parametrit.value("tili").toVariant().toString())));
            return;
        }
        const QDate alku = McpApu::pvm(parametrit, "alkupvm");
        const QDate loppu = McpApu::pvm(parametrit, "loppupvm");
        if( !alku.isValid() || !loppu.isValid()) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Anna tilin kanssa alkupvm ja loppupvm muodossa VVVV-KK-PP.")));
            return;
        }
        if( alku > loppu) {
            valmis(McpTulos::epaonnistui(QStringLiteral("alkupvm (%1) on loppupvm:n (%2) jälkeen.")
                                             .arg(alku.toString(Qt::ISODate), loppu.toString(Qt::ISODate))));
            return;
        }
        if( alku.daysTo(loppu) > 400) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Jakso on liian pitkä (enintään noin vuosi).")));
            return;
        }
        t->tili = static_cast<int>(tili);
        t->alku = alku;
        t->loppu = loppu;
        etsiTiliote(t);
    }
};

} // namespace

void rekisteroiTilioteTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new TilioteTyokalu);
}
