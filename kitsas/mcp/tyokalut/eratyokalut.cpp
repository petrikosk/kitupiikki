/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Tase-erien selvittelyn lukutyökalut:
 *   tase_erat     GET /saldot + GET /viennit (tileittäin)
 *   eran_viennit  GET /viennit?tili=N&era=ID (era 0: /viennit?tili=N ja suodatus)
 *
 * Erä-käsite: erän id = erän avaavan viennin id. Vienti kuuluu erään, kun
 * vienti.era.id == eräId; 0 = erittelemätön. Negatiiviset id:t ovat pilven
 * erityiseriä (-3 asiakas, -4 huoneisto, ks. model/eramap.h).
 *
 * Reittien vastausmuodot (ks. sqlite/routes/viennitroute.cpp, saldotroute.cpp, eraroute.cpp ja sqlite/sqliteroute.cpp):
 *   /viennit -> [ { id, pvm, tili, debet, kredit, selite, kohdennus, alvkoodi,
 *                   tosite: {id, pvm, tunniste, sarja, tyyppi},
 *                   kumppani: {id, nimi},
 *                   era: {id, tunniste, sarja, pvm, tositetyyppi, saldo}, ... } ]
 *       Nolla- ja tyhjäarvoiset kentät puuttuvat SQLite-vastauksesta (esim. era).
 *       SQLite: ?era=0 ei palauta mitään (eraid on NULL), joten erittelemättömät
 *       suodatetaan tilin kaikista vienneistä. Selausnäkymä käyttää samaa era-karttaa
 *       pilven vastauksesta (selaus/selausmodel.cpp).
 *   /saldot?pvm&tase    -> { "tilinumero": saldo }   (1-alkuiset debet − kredit, muut kredit − debet)
 *   /saldot?pvm&tili=N  -> { "N": saldo }            (toimii tasetileille; tulostileillä rikki SQLitessä)
 *
 * Reittiä /erat/selvittely ei käytetä (vain pilvessä). /erat?tili=N ei rajaa päivämäärällä
 * eikä /erat/erittely palauta täyden erittelyn tileille erän id:tä (SQLitessä era.id on
 * tositteen id), joten erien tila lasketaan päivälle pvm suoraan vienneistä.
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"

#include "db/kirjanpito.h"
#include "db/tilikausimodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tilityyppimodel.h"
#include "db/yhteysmodel.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QSet>
#include <QStringList>
#include <QObject>
#include <QVariantMap>
#include <QVariantList>
#include <QDate>

#include <algorithm>
#include <cmath>
#include <memory>

namespace {

// ---------------------------------------------------------------------------
// Apufunktiot
// ---------------------------------------------------------------------------

/** Havaintojen enimmäismäärä vastauksessa */
constexpr int HAVAINNOT_OLETUS = 100;
constexpr int HAVAINNOT_MAKSIMI = 500;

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

/** Valinnainen päivämääräparametri. Puuttuva -> QDate() ja true, virheellinen -> false. */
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
        if( d != std::floor(d) || std::fabs(d) > 2.0e9)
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

/** Totuusarvo parametrista (bool, "true"/"false", 1/0) */
bool totuusarvo(const QJsonObject& parametrit, const QString& avain, bool oletus)
{
    const QJsonValue arvo = parametrit.value(avain);
    if( arvo.isBool())
        return arvo.toBool();
    if( arvo.isDouble())
        return arvo.toDouble() != 0.0;
    if( arvo.isString()) {
        const QString s = arvo.toString().trimmed().toLower();
        if( s == "true" || s == "1" || s == "kyllä" || s == "kylla")
            return true;
        if( s == "false" || s == "0" || s == "ei")
            return false;
    }
    return oletus;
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
        raja = std::clamp<int>(raja, 1, maksimiRaja);
    }
    if( annettu(parametrit, "siirtyma")) {
        if( !kokonaisluku(parametrit, "siirtyma", siirtyma) || siirtyma < 0) {
            virhe = QObject::tr("Parametrin siirtyma pitää olla kokonaisluku, joka on vähintään 0.");
            return false;
        }
    }
    return true;
}

double euroa(qlonglong sentit)
{
    return McpApu::euro(McpApu::sentitEuroiksi(sentit));
}

/** Päivämäärä vastauksen kentästä (QDate tai ISO-merkkijono) */
QDate paiva(const QVariant& arvo)
{
    if( arvo.typeId() == QMetaType::QDate)
        return arvo.toDate();
    if( arvo.typeId() == QMetaType::QDateTime)
        return arvo.toDateTime().date();
    return QDate::fromString(arvo.toString().left(10), Qt::ISODate);
}

QString erittelytapaTeksti(int tapa)
{
    switch (tapa) {
    case Tili::TASEERITTELY_MUUTOKSET: return QStringLiteral("muutokset");
    case Tili::TASEERITTELY_LISTA: return QStringLiteral("lista");
    case Tili::TASEERITTELY_TAYSI: return QStringLiteral("taysi");
    default: return QStringLiteral("saldot");
    }
}

/** Pilven erityiserien tyyppi (model/eramap.h: Asiakas = -3, Huoneisto = -4) */
QString erityisEranTyyppi(int eraId)
{
    if( eraId >= 0)
        return QString();
    if( eraId % 10 == -3) return QStringLiteral("asiakas");
    if( eraId % 10 == -4) return QStringLiteral("huoneisto");
    return QStringLiteral("erityinen");
}

/** Onko tili vastaavaa-puolella (etumerkki debet − kredit) */
bool onVastaavaa(int numero)
{
    const Tili tili = kp()->tilit()->tiliNumerolla(numero);
    if( tili.onkoValidi())
        return tili.onko(TiliLaji::VASTAAVAA);
    return QString::number(numero).startsWith('1');
}

QString tunnusKartasta(const QVariantMap& map, const QDate& varaPvm)
{
    const int tunniste = map.value("tunniste").toInt();
    if( !tunniste)
        return QString();
    QDate pvm = paiva(map.value("pvm"));
    if( !pvm.isValid())
        pvm = varaPvm;
    return kp()->tositeTunnus(tunniste, pvm, map.value("sarja").toString());
}

// ---------------------------------------------------------------------------
// Vientien ja erien rakenteet
// ---------------------------------------------------------------------------

struct VientiTieto
{
    int id = 0;
    int eraId = 0;
    QDate pvm;
    int tositeId = 0;
    QString tunnus;
    QString selite;
    QString kumppani;
    int kumppaniId = 0;
    int kohdennus = 0;
    qlonglong debet = 0;
    qlonglong kredit = 0;
    qlonglong summa = 0;        // Tilin luonteen mukaan: vastaavaa debet − kredit, muut kredit − debet
    QVariantMap eraMap;
};

VientiTieto lueVienti(const QVariantMap& vienti, bool vastaavaa)
{
    VientiTieto t;
    t.id = vienti.value("id").toInt();
    t.pvm = paiva(vienti.value("pvm"));

    const QVariant eraArvo = vienti.value("era");
    if( eraArvo.typeId() == QMetaType::QVariantMap) {
        t.eraMap = eraArvo.toMap();
        t.eraId = t.eraMap.value("id").toInt();
    } else if( eraArvo.isValid() && !eraArvo.isNull()) {
        t.eraId = eraArvo.toInt();
    } else if( vienti.contains("eraid")) {
        t.eraId = vienti.value("eraid").toInt();
    }

    const QVariant tositeArvo = vienti.value("tosite");
    QVariantMap tosite;
    if( tositeArvo.typeId() == QMetaType::QVariantMap) {
        tosite = tositeArvo.toMap();
        t.tositeId = tosite.value("id").toInt();
    } else {
        t.tositeId = tositeArvo.toInt();
    }
    t.tunnus = tunnusKartasta(tosite, t.pvm);

    t.selite = vienti.value("selite").toString();

    const QVariant kumppaniArvo = vienti.value("kumppani");
    if( kumppaniArvo.typeId() == QMetaType::QVariantMap) {
        const QVariantMap kmap = kumppaniArvo.toMap();
        t.kumppani = kmap.value("nimi").toString();
        t.kumppaniId = kmap.value("id").toInt();
    } else if( kumppaniArvo.typeId() == QMetaType::QString) {
        t.kumppani = kumppaniArvo.toString();
    }

    t.kohdennus = vienti.value("kohdennus").toInt();
    t.debet = McpApu::sentteina(vienti.value("debet"));
    t.kredit = McpApu::sentteina(vienti.value("kredit"));
    t.summa = vastaavaa ? t.debet - t.kredit : t.kredit - t.debet;
    return t;
}

struct EraTieto
{
    int id = 0;
    bool avausTililla = false;     // Avaava vienti (id == eräId) löytyi tämän tilin vienneistä
    QDate pvm;
    int tositeId = 0;
    QString tunnus;
    QString selite;
    QString kumppani;
    int kumppaniId = 0;
    qlonglong alkuperainen = 0;
    qlonglong saldo = 0;
    int vienteja = 0;
    QDate viimeisin;
    QList<int> vientiIdt;
};

struct TiliAnalyysi
{
    int numero = 0;
    QString nimi;
    int erittelytapa = Tili::TASEERITTELY_SALDOT;
    bool vastaavaa = true;
    bool saldoTiedossa = false;
    qlonglong saldo = 0;                    // /saldot-reitiltä
    bool viennitHaettu = false;
    qlonglong viennitYhteensa = 0;          // Vientien summa (tarkistus)
    qlonglong eritelty = 0;                 // Erien saldojen summa
    qlonglong erittelematonViennit = 0;     // Erittelemättömien vientien summa
    int vienteja = 0;
    QMap<int, EraTieto> erat;
    QList<VientiTieto> erittelemattomat;

    qlonglong tilinSaldo() const { return saldoTiedossa ? saldo : viennitYhteensa; }
    qlonglong erittelematon() const { return viennitHaettu ? tilinSaldo() - eritelty : 0; }

    int avoimia() const
    {
        int n = 0;
        for(const EraTieto& e : erat)
            if( e.saldo != 0) n++;
        return n;
    }
};

void analysoiViennit(TiliAnalyysi& a, const QVariant& vastaus)
{
    a.viennitHaettu = true;
    const QVariantList lista = vastaus.toList();
    for(const QVariant& item : lista) {
        const VientiTieto v = lueVienti(item.toMap(), a.vastaavaa);
        a.vienteja++;
        a.viennitYhteensa += v.summa;

        if( v.eraId == 0) {
            a.erittelematonViennit += v.summa;
            a.erittelemattomat.append(v);
            continue;
        }

        EraTieto& e = a.erat[v.eraId];
        if( e.id == 0) {
            e.id = v.eraId;
            // Varatiedot era-kartasta siltä varalta, ettei avaavaa vientiä ole tällä tilillä
            e.pvm = paiva(v.eraMap.value("pvm"));
            e.tunnus = tunnusKartasta(v.eraMap, e.pvm);
            if( v.eraMap.contains("selite"))
                e.selite = v.eraMap.value("selite").toString();
        }
        e.saldo += v.summa;
        e.vienteja++;
        e.vientiIdt.append(v.id);
        if( !e.viimeisin.isValid() || v.pvm > e.viimeisin)
            e.viimeisin = v.pvm;

        if( v.id == v.eraId) {
            e.avausTililla = true;
            e.pvm = v.pvm;
            e.tositeId = v.tositeId;
            if( !v.tunnus.isEmpty()) e.tunnus = v.tunnus;
            e.selite = v.selite;
            if( !v.kumppani.isEmpty() || v.kumppaniId) {
                e.kumppani = v.kumppani;
                e.kumppaniId = v.kumppaniId;
            }
            e.alkuperainen = v.summa;
        } else if( !e.avausTililla) {
            if( e.kumppani.isEmpty() && !v.kumppani.isEmpty()) {
                e.kumppani = v.kumppani;
                e.kumppaniId = v.kumppaniId;
            }
            if( e.selite.isEmpty())
                e.selite = v.selite;
            if( !e.pvm.isValid())
                e.pvm = v.pvm;
        }
    }

    a.eritelty = 0;
    for(const EraTieto& e : a.erat)
        a.eritelty += e.saldo;
}

QJsonObject eraJson(const EraTieto& e, const QDate& pvm)
{
    QJsonObject o;
    o.insert("era_id", e.id);
    if( e.pvm.isValid()) {
        o.insert("pvm", e.pvm.toString(Qt::ISODate));
        o.insert("ika_paivia", static_cast<int>(e.pvm.daysTo(pvm)));
    }
    if( !e.tunnus.isEmpty())
        o.insert("tositetunniste", e.tunnus);
    if( e.tositeId)
        o.insert("tosite_id", e.tositeId);
    if( !e.selite.isEmpty())
        o.insert("selite", e.selite);
    if( !e.kumppani.isEmpty())
        o.insert("kumppani", e.kumppani);
    if( e.kumppaniId)
        o.insert("kumppani_id", e.kumppaniId);
    if( e.avausTililla)
        o.insert("alkuperainen_summa", euroa(e.alkuperainen));
    o.insert("avoin_saldo", euroa(e.saldo));
    o.insert("vienteja", e.vienteja);
    if( e.viimeisin.isValid())
        o.insert("viimeisin_vienti", e.viimeisin.toString(Qt::ISODate));
    const QString tyyppi = erityisEranTyyppi(e.id);
    if( !tyyppi.isEmpty())
        o.insert("erityisera", tyyppi);
    else if( !e.avausTililla)
        o.insert("avaus_puuttuu_tililta", true);
    return o;
}

QString eranKuvaus(const EraTieto& e)
{
    QStringList osat;
    osat << QObject::tr("erä %1").arg(e.id);
    if( !e.tunnus.isEmpty()) osat << e.tunnus;
    if( e.pvm.isValid()) osat << e.pvm.toString(Qt::ISODate);
    if( !e.kumppani.isEmpty()) osat << e.kumppani;
    else if( !e.selite.isEmpty()) osat << e.selite;
    return osat.join(", ");
}

bool samaKumppani(int idA, const QString& nimiA, int idB, const QString& nimiB)
{
    if( idA && idB)
        return idA == idB;
    if( !nimiA.isEmpty() && !nimiB.isEmpty())
        return nimiA.compare(nimiB, Qt::CaseInsensitive) == 0;
    return false;
}

bool kumppaniPuuttuu(int id, const QString& nimi)
{
    return id == 0 && nimi.isEmpty();
}

// ---------------------------------------------------------------------------
// Havainnot
// ---------------------------------------------------------------------------

struct HavaintoAsetukset
{
    QDate pvm;
    int vanhanaPaivia = 365;
    qlonglong pyoristysraja = 100;   // sentteinä
};

int vakavuusJarjestys(const QJsonObject& h)
{
    const QString v = h.value("vakavuus").toString();
    if( v == "varoitus") return 0;
    if( v == "huomio") return 1;
    return 2;
}

QJsonObject havainto(const QString& tyyppi, const QString& vakavuus, int tili, const QString& kuvaus)
{
    return QJsonObject{
        {"tyyppi", tyyppi},
        {"vakavuus", vakavuus},
        {"tili", tili},
        {"kuvaus", kuvaus}
    };
}

QJsonArray kohdistusLista(const QList<int>& vientiIdt, int eraId)
{
    QJsonArray lista;
    for(int vientiId : vientiIdt) {
        if( vientiId)
            lista.append(QJsonObject{{"vienti_id", vientiId}, {"era_id", eraId}});
    }
    return lista;
}

/**
 * Laskee tilin havainnot. ongelmaErat saa niiden erien id:t, joihin havainto liittyy.
 */
QList<QJsonObject> tilinHavainnot(const TiliAnalyysi& a, const HavaintoAsetukset& asetukset,
                                  QSet<int>& ongelmaErat)
{
    QList<QJsonObject> tulos;
    if( !a.viennitHaettu)
        return tulos;

    const bool eritellaan = a.erittelytapa == Tili::TASEERITTELY_LISTA ||
                            a.erittelytapa == Tili::TASEERITTELY_TAYSI;
    const QString tiliTeksti = QString("%1 %2").arg(a.numero).arg(a.nimi);

    // 1) Erittelemätön saldo erittelevällä tilillä
    const qlonglong erittelematon = a.erittelematon();
    if( eritellaan && erittelematon != 0) {
        QJsonObject h = havainto("erittelematon_saldo", "varoitus", a.numero,
            QObject::tr("Tilillä %1 on erittelemätöntä saldoa %2 € (tilin saldo %3 €, erille eritelty %4 €, "
                        "erittelemättömiä vientejä %5 kpl).")
                .arg(tiliTeksti)
                .arg(QString::number(euroa(erittelematon), 'f', 2))
                .arg(QString::number(euroa(a.tilinSaldo()), 'f', 2))
                .arg(QString::number(euroa(a.eritelty), 'f', 2))
                .arg(a.erittelemattomat.count()));
        h.insert("summa", euroa(erittelematon));
        h.insert("ehdotus", QObject::tr("Katso erittelemättömät viennit työkalulla eran_viennit (tili %1, era_id 0) "
                                        "ja kohdista ne oikeille erille työkalulla erat_kohdista.").arg(a.numero));
        tulos.append(h);
    }

    // 2) Saldojen täsmäys: vientien summa vs. /saldot
    if( a.saldoTiedossa && a.viennitYhteensa != a.saldo) {
        QJsonObject h = havainto("saldo_ei_tasmaa", "huomio", a.numero,
            QObject::tr("Tilin %1 vientien summa %2 € poikkeaa tilin saldosta %3 €. Erittelemätön osuus on "
                        "laskettu tilin saldosta.")
                .arg(tiliTeksti)
                .arg(QString::number(euroa(a.viennitYhteensa), 'f', 2))
                .arg(QString::number(euroa(a.saldo), 'f', 2)));
        h.insert("summa", euroa(a.saldo - a.viennitYhteensa));
        tulos.append(h);
    }

    // Avoimet erät päivämääräjärjestyksessä
    QList<EraTieto> avoimet;
    for(const EraTieto& e : a.erat)
        if( e.saldo != 0) avoimet.append(e);
    std::sort(avoimet.begin(), avoimet.end(), [](const EraTieto& x, const EraTieto& y) {
        if( x.pvm != y.pvm) return x.pvm < y.pvm;
        return x.id < y.id;
    });

    for(const EraTieto& e : avoimet) {
        // 3) Väärä etumerkki
        if( e.saldo < 0) {
            QJsonObject h = havainto("vastakkainen_etumerkki", "varoitus", a.numero,
                QObject::tr("Erän saldo on tilin luonteelle vastakkaismerkkinen (%1 €): %2. "
                            "Esim. velkatilin erä on debet-saldolla tai saatavatilin erä kredit-saldolla, "
                            "mikä viittaa ylisuoritukseen, tuplamaksuun tai väärälle erälle kohdistettuun maksuun.")
                    .arg(QString::number(euroa(e.saldo), 'f', 2))
                    .arg(eranKuvaus(e)));
            h.insert("era_id", e.id);
            h.insert("summa", euroa(e.saldo));
            tulos.append(h);
            ongelmaErat.insert(e.id);
        }

        // 4) Lähes nolla (pyöristys)
        const qlonglong itseisarvo = e.saldo < 0 ? -e.saldo : e.saldo;
        if( itseisarvo <= asetukset.pyoristysraja) {
            QJsonObject h = havainto("lahes_nolla", "huomio", a.numero,
                QObject::tr("Erän avoin saldo on vain %1 € (%2) – todennäköisesti pyöristys- tai kurssiero.")
                    .arg(QString::number(euroa(e.saldo), 'f', 2))
                    .arg(eranKuvaus(e)));
            h.insert("era_id", e.id);
            h.insert("summa", euroa(e.saldo));
            h.insert("ehdotus", QObject::tr("Kirjaa erotus erälle %1 esim. työkalulla korjaustosite_luo "
                                            "(vienti tilille %2 era_id %1 ja vastavienti pyöristys-/kurssieroille).")
                                    .arg(e.id).arg(a.numero));
            tulos.append(h);
            ongelmaErat.insert(e.id);
        }

        // 5) Vanha avoin erä
        // (täyden erittelyn tileillä, esim. käyttöomaisuus, vanhat erät ovat normaaleja)
        if( a.erittelytapa != Tili::TASEERITTELY_TAYSI &&
            e.pvm.isValid() && e.pvm.daysTo(asetukset.pvm) > asetukset.vanhanaPaivia) {
            QJsonObject h = havainto("vanha_era", "huomio", a.numero,
                QObject::tr("Erä on ollut avoinna %1 päivää (%2, avoinna %3 €).")
                    .arg(e.pvm.daysTo(asetukset.pvm))
                    .arg(eranKuvaus(e))
                    .arg(QString::number(euroa(e.saldo), 'f', 2)));
            h.insert("era_id", e.id);
            h.insert("summa", euroa(e.saldo));
            h.insert("ehdotus", QObject::tr("Tarkista, onko erä jo suoritettu (maksu kirjattu toiselle erälle tai "
                                            "erittelemättömäksi) tai pitäisikö se kirjata luottotappioksi / pois."));
            tulos.append(h);
            ongelmaErat.insert(e.id);
        }

        // Avaus ei tällä tilillä
        if( e.id > 0 && !e.avausTililla) {
            QJsonObject h = havainto("eran_avaus_puuttuu", "huomio", a.numero,
                QObject::tr("Erän %1 avaavaa vientiä ei ole tilillä %2 päivään %3 mennessä "
                            "(erä on avattu toisella tilillä tai myöhemmin).")
                    .arg(e.id).arg(a.numero).arg(asetukset.pvm.toString(Qt::ISODate)));
            h.insert("era_id", e.id);
            h.insert("summa", euroa(e.saldo));
            tulos.append(h);
            ongelmaErat.insert(e.id);
        }
    }

    // 6) Samansuuruiset vastakkaismerkkiset erät (todennäköinen kohdistuspari)
    QSet<int> kaytetyt;
    for(const EraTieto& n : avoimet) {
        if( n.saldo >= 0 || n.id <= 0 || kaytetyt.contains(n.id))
            continue;
        QList<const EraTieto*> samat;
        QList<const EraTieto*> kaikki;
        for(const EraTieto& p : avoimet) {
            if( p.saldo != -n.saldo || p.id <= 0 || kaytetyt.contains(p.id))
                continue;
            kaikki.append(&p);
            if( samaKumppani(n.kumppaniId, n.kumppani, p.kumppaniId, p.kumppani))
                samat.append(&p);
        }
        const EraTieto* pari = nullptr;
        QString luottamus;
        if( !samat.isEmpty()) {
            pari = samat.first();
            luottamus = QStringLiteral("korkea");
        } else if( kaikki.count() == 1 &&
                   (kumppaniPuuttuu(n.kumppaniId, n.kumppani) ||
                    kumppaniPuuttuu(kaikki.first()->kumppaniId, kaikki.first()->kumppani))) {
            pari = kaikki.first();
            luottamus = QStringLiteral("matala");
        }
        if( !pari)
            continue;
        kaytetyt.insert(n.id);
        kaytetyt.insert(pari->id);

        QJsonObject h = havainto("kohdistuspari", "huomio", a.numero,
            QObject::tr("Erät ovat samansuuruiset ja vastakkaismerkkiset: %1 (%2 €) ja %3 (%4 €). "
                        "Todennäköisesti suoritus on kirjattu uudeksi eräksi eikä alkuperäiselle erälle.")
                .arg(eranKuvaus(n))
                .arg(QString::number(euroa(n.saldo), 'f', 2))
                .arg(eranKuvaus(*pari))
                .arg(QString::number(euroa(pari->saldo), 'f', 2)));
        h.insert("era_id", pari->id);
        h.insert("vastaera_id", n.id);
        h.insert("summa", euroa(pari->saldo));
        h.insert("luottamus", luottamus);
        h.insert("ehdotus", QObject::tr("Siirrä erän %1 viennit erälle %2 työkalulla erat_kohdista "
                                        "(ensin kuivaharjoitus). Tarkista ennen sitä erän viennit työkalulla eran_viennit.")
                                .arg(n.id).arg(pari->id));
        h.insert("tyokalu", QStringLiteral("erat_kohdista"));
        h.insert("kohdistukset", kohdistusLista(n.vientiIdt, pari->id));
        tulos.append(h);
        ongelmaErat.insert(n.id);
        ongelmaErat.insert(pari->id);
    }

    // 7) Erittelemätön vienti, joka kuittaa avoimen erän
    if( eritellaan && erittelematon != 0) {
        int ehdotuksia = 0;
        for(const VientiTieto& v : a.erittelemattomat) {
            if( v.summa == 0 || v.id == 0 || ehdotuksia >= 50)
                continue;
            QList<const EraTieto*> samat;
            QList<const EraTieto*> kaikki;
            for(const EraTieto& e : avoimet) {
                if( e.id <= 0 || kaytetyt.contains(e.id) || e.saldo != -v.summa)
                    continue;
                kaikki.append(&e);
                if( samaKumppani(v.kumppaniId, v.kumppani, e.kumppaniId, e.kumppani))
                    samat.append(&e);
            }
            const EraTieto* era = nullptr;
            QString luottamus;
            if( !samat.isEmpty()) {
                era = samat.first();
                luottamus = QStringLiteral("korkea");
            } else if( kaikki.count() == 1 && kumppaniPuuttuu(v.kumppaniId, v.kumppani)) {
                era = kaikki.first();
                luottamus = QStringLiteral("matala");
            }
            if( !era)
                continue;
            kaytetyt.insert(era->id);
            ehdotuksia++;

            QJsonObject h = havainto("kohdistamaton_suoritus", "huomio", a.numero,
                QObject::tr("Erittelemätön vienti %1 (%2, %3, %4 €) kuittaisi avoimen erän %5 (%6 €).")
                    .arg(v.id)
                    .arg(v.tunnus.isEmpty() ? QString::number(v.tositeId) : v.tunnus)
                    .arg(v.pvm.toString(Qt::ISODate))
                    .arg(QString::number(euroa(v.summa), 'f', 2))
                    .arg(eranKuvaus(*era))
                    .arg(QString::number(euroa(era->saldo), 'f', 2)));
            h.insert("era_id", era->id);
            h.insert("vienti_id", v.id);
            h.insert("summa", euroa(v.summa));
            h.insert("luottamus", luottamus);
            h.insert("ehdotus", QObject::tr("Kohdista vienti %1 erälle %2 työkalulla erat_kohdista (ensin kuivaharjoitus).")
                                    .arg(v.id).arg(era->id));
            h.insert("tyokalu", QStringLiteral("erat_kohdista"));
            h.insert("kohdistukset", kohdistusLista(QList<int>{v.id}, era->id));
            tulos.append(h);
            ongelmaErat.insert(era->id);
        }
    }

    return tulos;
}

QJsonObject tiliRivi(const TiliAnalyysi& a, int havaintoja)
{
    QJsonObject o{
        {"tili", a.numero},
        {"nimi", a.nimi},
        {"erittelytapa", erittelytapaTeksti(a.erittelytapa)},
        {"saldo", euroa(a.tilinSaldo())}
    };
    if( a.viennitHaettu) {
        o.insert("eriteltyjen_summa", euroa(a.eritelty));
        o.insert("erittelematon", euroa(a.erittelematon()));
        o.insert("avoimia_eria", a.avoimia());
        o.insert("havaintoja", havaintoja);
    }
    return o;
}

// ---------------------------------------------------------------------------
// tase_erat
// ---------------------------------------------------------------------------

class TaseEratTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tase_erat"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Tase-erien selvittely päivälle pvm (oletus: kirjanpidon nykyinen päivä). "
            "Ilman tiliä: jokaisesta tasetilistä {tili, nimi, erittelytapa (saldot|muutokset|lista|taysi), saldo} "
            "ja erittelevistä tileistä (lista/taysi) lisäksi eriteltyjen_summa, erittelematon, avoimia_eria ja havaintoja. "
            "Tilin kanssa: tilin yhteenveto ja avoimet erät {era_id, pvm, ika_paivia, tositetunniste, tosite_id, selite, "
            "kumppani, alkuperainen_summa, avoin_saldo, vienteja, viimeisin_vienti} sivutettuna kentässä avoimet_erat. "
            "Erän id on erän avaavan viennin id; era_id 0 = erittelemättömät. "
            "Etumerkit tilin luonteen mukaan: vastaavaa debet − kredit, vastattavaa kredit − debet, joten normaali erä on "
            "positiivinen (esim. ostovelka kredit-saldolla) ja negatiivinen avoin saldo on poikkeava. "
            "havainnot: {tyyppi, vakavuus (varoitus|huomio), tili, kuvaus, era_id?, summa?, ehdotus?, luottamus?, "
            "tyokalu?, kohdistukset? [{vienti_id, era_id}]}. Tyypit: erittelematon_saldo, saldo_ei_tasmaa, "
            "vastakkainen_etumerkki, lahes_nolla, vanha_era, eran_avaus_puuttuu, kohdistuspari (samansuuruiset "
            "vastakkaismerkkiset erät, kohdistukset valmiina erat_kohdista-työkalulle) ja kohdistamaton_suoritus "
            "(erittelemätön vienti, joka kuittaisi avoimen erän). Ehdotukset ovat heuristisia: tarkista viennit "
            "työkalulla eran_viennit ennen korjausta. Vain luku.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type":"object",
            "properties":{
                "pvm":{"type":"string","format":"date","description":"Päivä (VVVV-KK-PP), jonka lopun tilanne selvitetään. Oletus: kirjanpidon nykyinen päivä. Tilikauden päätöksessä käytä kauden viimeistä päivää."},
                "tili":{"type":"integer","description":"Valinnainen tasetilin numero. Annettuna palautetaan tilin avoimet erät ja tilin havainnot."},
                "vain_ongelmat":{"type":"boolean","default":false,"description":"true = vain tilit (ilman tiliä) tai erät (tilin kanssa), joihin liittyy havainto."},
                "vanhana_paivia":{"type":"integer","minimum":1,"default":365,"description":"Montako päivää avoinna ollut erä katsotaan vanhaksi (oletus 365)."},
                "pyoristysraja":{"type":"number","minimum":0,"default":1.0,"description":"Avoin saldo euroina, jota pienempi tai yhtä suuri erä raportoidaan lähes nollaksi (oletus 1.00)."},
                "raja":{"type":"integer","minimum":1,"maximum":1000,"default":200,"description":"Palautettavien rivien (tilit tai erät) enimmäismäärä (oletus 200, enintään 1000)."},
                "siirtyma":{"type":"integer","minimum":0,"default":0,"description":"Montako ensimmäistä riviä ohitetaan (sivutus)."},
                "havainnot_raja":{"type":"integer","minimum":1,"maximum":500,"default":100,"description":"Palautettavien havaintojen enimmäismäärä (oletus 100). Varoitukset ensin."}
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
        QDate pvm;
        if( !valinnainenPvm(parametrit, "pvm", pvm, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }
        if( !pvm.isValid())
            pvm = kp()->paivamaara();

        // Tili
        int tilinumero = 0;
        if( annettu(parametrit, "tili")) {
            if( !kokonaisluku(parametrit, "tili", tilinumero) || tilinumero <= 0) {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametrin tili pitää olla tilinumero (kokonaisluku), esim. 2871.")));
                return;
            }
            const Tili tili = kp()->tilit()->tiliNumerolla(tilinumero);
            if( !tili.onkoValidi()) {
                valmis(McpTulos::epaonnistui(
                    QObject::tr("Tiliä %1 ei löydy tilikartasta. Tilit saat työkalulla tilit.").arg(tilinumero)));
                return;
            }
            if( !tili.onko(TiliLaji::TASE)) {
                valmis(McpTulos::epaonnistui(
                    QObject::tr("Tili %1 ei ole tasetili. Tase-eriä on vain tase-tileillä (vastaavaa/vastattavaa).").arg(tilinumero)));
                return;
            }
        }

        const bool vainOngelmat = totuusarvo(parametrit, "vain_ongelmat", false);

        HavaintoAsetukset asetukset;
        asetukset.pvm = pvm;
        if( annettu(parametrit, "vanhana_paivia")) {
            if( !kokonaisluku(parametrit, "vanhana_paivia", asetukset.vanhanaPaivia) || asetukset.vanhanaPaivia < 1) {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametrin vanhana_paivia pitää olla positiivinen kokonaisluku.")));
                return;
            }
        }
        if( annettu(parametrit, "pyoristysraja")) {
            asetukset.pyoristysraja = McpApu::sentteina(parametrit.value("pyoristysraja").toVariant());
            if( asetukset.pyoristysraja < 0) {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametri pyoristysraja ei voi olla negatiivinen.")));
                return;
            }
        }

        int siirtyma = 0, raja = 200;
        if( !sivutus(parametrit, 200, 1000, siirtyma, raja, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }
        int havainnotRaja = HAVAINNOT_OLETUS;
        if( annettu(parametrit, "havainnot_raja")) {
            if( !kokonaisluku(parametrit, "havainnot_raja", havainnotRaja) || havainnotRaja < 1) {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametrin havainnot_raja pitää olla positiivinen kokonaisluku.")));
                return;
            }
            havainnotRaja = std::clamp<int>(havainnotRaja, 1, HAVAINNOT_MAKSIMI);
        }

        // Analysoitavat tilit: annettu tili tai kaikki erittelevät tasetilit
        QList<int> analysoitavat;
        if( tilinumero) {
            analysoitavat.append(tilinumero);
        } else {
            TiliModel* tilit = kp()->tilit();
            for(int i = 0; i < tilit->rowCount(); i++) {
                const Tili* tili = tilit->tiliPIndeksilla(i);
                if( tili && tili->otsikkotaso() == 0 && tili->numero() > 0 &&
                    tili->onko(TiliLaji::TASE) && tili->eritellaankoTase())
                    analysoitavat.append(tili->numero());
            }
        }

        McpKutsu::Attribuutit saldoAttr{{"pvm", pvm.toString(Qt::ISODate)}};
        if( tilinumero)
            saldoAttr.append({"tili", QString::number(tilinumero)});
        else
            saldoAttr.append({"tase", QString()});

        McpKokoaja* kokoaja = new McpKokoaja(1 + analysoitavat.count(),
            [valmis, pvm, tilinumero, analysoitavat, asetukset, vainOngelmat, siirtyma, raja,
             havainnotRaja](const QList<QVariant>& tulokset) {
                valmis(McpTulos::ok(muodosta(tulokset, pvm, tilinumero, analysoitavat, asetukset,
                                             vainOngelmat, siirtyma, raja, havainnotRaja)));
            },
            [valmis](const QString& virhe) {
                valmis(McpTulos::epaonnistui(virhe));
            });

        McpKutsu::hae("/saldot", saldoAttr, kokoaja->okIndeksille(0), kokoaja->virheFunktio());
        for(int i = 0; i < analysoitavat.count(); i++) {
            McpKutsu::Attribuutit vientiAttr{
                {"tili", QString::number(analysoitavat.at(i))},
                {"loppupvm", pvm.toString(Qt::ISODate)}
            };
            McpKutsu::hae("/viennit", vientiAttr, kokoaja->okIndeksille(i + 1), kokoaja->virheFunktio());
        }
    }

private:
    static TiliAnalyysi uusiAnalyysi(int numero)
    {
        TiliAnalyysi a;
        a.numero = numero;
        const Tili tili = kp()->tilit()->tiliNumerolla(numero);
        if( tili.onkoValidi()) {
            a.nimi = tili.nimi();
            a.erittelytapa = tili.taseErittelyTapa();
        }
        a.vastaavaa = onVastaavaa(numero);
        return a;
    }

    static QJsonObject muodosta(const QList<QVariant>& tulokset, const QDate& pvm, int tilinumero,
                                const QList<int>& analysoitavat, const HavaintoAsetukset& asetukset,
                                bool vainOngelmat, int siirtyma, int raja, int havainnotRaja)
    {
        // Saldot
        QMap<int, TiliAnalyysi> analyysit;
        const QVariantMap saldot = tulokset.value(0).toMap();
        for(auto iter = saldot.constBegin(); iter != saldot.constEnd(); ++iter) {
            bool ok = false;
            const int numero = iter.key().toInt(&ok);
            if( !ok || numero <= 0)
                continue;
            if( tilinumero && numero != tilinumero)
                continue;
            const Tili tili = kp()->tilit()->tiliNumerolla(numero);
            if( tili.onkoValidi() ? !tili.onko(TiliLaji::TASE)
                                  : !(iter.key().startsWith('1') || iter.key().startsWith('2')))
                continue;
            TiliAnalyysi a = uusiAnalyysi(numero);
            a.saldoTiedossa = true;
            a.saldo = McpApu::sentteina(iter.value());
            analyysit.insert(numero, a);
        }

        // Viennit
        for(int i = 0; i < analysoitavat.count(); i++) {
            const int numero = analysoitavat.at(i);
            if( !analyysit.contains(numero))
                analyysit.insert(numero, uusiAnalyysi(numero));
            analysoiViennit(analyysit[numero], tulokset.value(i + 1));
        }

        // Havainnot ja rivit
        QList<QJsonObject> havainnot;
        QJsonArray rivit;
        QSet<int> ongelmaErat;
        int eriteltavia = 0;
        int erittelemattomiaTileja = 0;
        int avoimiaYhteensa = 0;

        for(auto iter = analyysit.constBegin(); iter != analyysit.constEnd(); ++iter) {
            const TiliAnalyysi& a = iter.value();
            const QList<QJsonObject> tilin = tilinHavainnot(a, asetukset, ongelmaErat);
            havainnot.append(tilin);

            if( a.viennitHaettu) {
                eriteltavia++;
                avoimiaYhteensa += a.avoimia();
                if( a.erittelematon() != 0 && (a.erittelytapa == Tili::TASEERITTELY_LISTA ||
                                               a.erittelytapa == Tili::TASEERITTELY_TAYSI))
                    erittelemattomiaTileja++;
            }

            if( tilinumero)
                continue;
            // Yleiskuvaan: tilit, joilla saldoa tai avoimia eriä
            if( a.tilinSaldo() == 0 && (!a.viennitHaettu || (a.avoimia() == 0 && a.erittelematon() == 0)))
                continue;
            if( vainOngelmat && tilin.isEmpty())
                continue;
            rivit.append(tiliRivi(a, tilin.count()));
        }

        // Havainnot vakavuusjärjestykseen ja rajaus
        std::stable_sort(havainnot.begin(), havainnot.end(), [](const QJsonObject& x, const QJsonObject& y) {
            return vakavuusJarjestys(x) < vakavuusJarjestys(y);
        });
        QJsonObject tyypeittain;
        QJsonArray havainnotJson;
        for(const QJsonObject& h : havainnot) {
            const QString tyyppi = h.value("tyyppi").toString();
            tyypeittain.insert(tyyppi, tyypeittain.value(tyyppi).toInt() + 1);
            if( havainnotJson.count() < havainnotRaja)
                havainnotJson.append(h);
        }

        QJsonObject tulos{
            {"pvm", pvm.toString(Qt::ISODate)},
            {"havainnot", havainnotJson},
            {"havaintoja_yhteensa", static_cast<int>(havainnot.count())},
            {"havainnot_tyypeittain", tyypeittain}
        };
        if( havainnot.count() > havainnotRaja)
            tulos.insert("havainnot_katkaistu", true);

        const Tilikausi kausi = kp()->tilikaudet()->tilikausiPaivalle(pvm);
        if( kausi.alkaa().isValid())
            tulos.insert("tilikausi", McpApu::tilikausiJson(kausi));

        if( tilinumero) {
            const TiliAnalyysi a = analyysit.contains(tilinumero) ? analyysit.value(tilinumero)
                                                                   : uusiAnalyysi(tilinumero);
            int tilinHavaintoja = 0;
            for(const QJsonObject& h : havainnot)
                if( h.value("tili").toInt() == tilinumero) tilinHavaintoja++;
            QJsonObject rivi = tiliRivi(a, tilinHavaintoja);
            rivi.insert("erittelemattomia_vienteja", static_cast<int>(a.erittelemattomat.count()));
            rivi.insert("erittelemattomien_vientien_summa", euroa(a.erittelematonViennit));
            rivi.insert("vienteja", a.vienteja);
            tulos.insert("tili", rivi);

            QList<EraTieto> avoimet;
            for(const EraTieto& e : a.erat) {
                if( e.saldo == 0)
                    continue;
                if( vainOngelmat && !ongelmaErat.contains(e.id))
                    continue;
                avoimet.append(e);
            }
            std::sort(avoimet.begin(), avoimet.end(), [](const EraTieto& x, const EraTieto& y) {
                if( x.pvm != y.pvm) return x.pvm < y.pvm;
                return x.id < y.id;
            });
            QJsonArray eraRivit;
            for(const EraTieto& e : avoimet)
                eraRivit.append(eraJson(e, pvm));
            tulos.insert("avoimet_erat", McpApu::sivuta(eraRivit, siirtyma, raja));

            if( !(a.erittelytapa == Tili::TASEERITTELY_LISTA || a.erittelytapa == Tili::TASEERITTELY_TAYSI))
                tulos.insert("huomautus", QObject::tr("Tilin tase-erittelytapa on %1, joten tilillä ei normaalisti "
                                                     "seurata eriä. Erät on laskettu vientien erämerkinnöistä.")
                                             .arg(erittelytapaTeksti(a.erittelytapa)));
        } else {
            tulos.insert("tilit", McpApu::sivuta(rivit, siirtyma, raja));
            tulos.insert("yhteenveto", QJsonObject{
                {"eriteltavia_tileja", eriteltavia},
                {"erittelematonta_saldoa_tileilla", erittelemattomiaTileja},
                {"avoimia_eria", avoimiaYhteensa}
            });
        }
        return tulos;
    }
};

// ---------------------------------------------------------------------------
// eran_viennit
// ---------------------------------------------------------------------------

class EranViennitTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("eran_viennit"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Palauttaa kaikki tilin yhteen tase-erään kuuluvat viennit päivämääräjärjestyksessä juoksevalla saldolla. "
            "era_id on erän avaavan viennin id (ks. tase_erat); era_id 0 = tilin erittelemättömät viennit. "
            "Rivit {vienti_id, tosite_id, tositetunniste, pvm, selite, kumppani, debet, kredit, summa, saldo, "
            "avaa_eran?}: summa ja saldo tilin luonteen mukaan (vastaavaa debet − kredit, muut kredit − debet). "
            "Lisäksi era (avaavan viennin tiedot), alkusaldo (ennen alkupvm:ää), saldo (loppupvm:n lopussa), "
            "debet_yhteensa, kredit_yhteensa ja avoin. Viennit sivutettuna kentässä viennit. "
            "vienti_id:itä voi käyttää erat_kohdista-työkalussa. Vain luku.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type":"object",
            "properties":{
                "tili":{"type":"integer","description":"Tilinumero (pakollinen)."},
                "era_id":{"type":"integer","description":"Erän id (erän avaavan viennin id, pakollinen). 0 = tilin erittelemättömät viennit."},
                "alkupvm":{"type":"string","format":"date","description":"Valinnainen: näytä vain tästä päivästä alkaen (aiemmat viennit lasketaan alkusaldoon)."},
                "loppupvm":{"type":"string","format":"date","description":"Valinnainen: huomioi viennit tähän päivään asti."},
                "raja":{"type":"integer","minimum":1,"maximum":1000,"default":200,"description":"Palautettavien vientien enimmäismäärä (oletus 200)."},
                "siirtyma":{"type":"integer","minimum":0,"default":0,"description":"Montako ensimmäistä vientiä ohitetaan (sivutus)."}
            },
            "required":["tili","era_id"],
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

        int tilinumero = 0;
        if( !annettu(parametrit, "tili") || !kokonaisluku(parametrit, "tili", tilinumero) || tilinumero <= 0) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametri tili (tilinumero) puuttuu tai on virheellinen.")));
            return;
        }
        const Tili tili = kp()->tilit()->tiliNumerolla(tilinumero);
        if( !tili.onkoValidi()) {
            valmis(McpTulos::epaonnistui(
                QObject::tr("Tiliä %1 ei löydy tilikartasta. Tilit saat työkalulla tilit.").arg(tilinumero)));
            return;
        }

        int eraId = 0;
        if( !annettu(parametrit, "era_id") || !kokonaisluku(parametrit, "era_id", eraId)) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametri era_id puuttuu tai on virheellinen (0 = erittelemättömät).")));
            return;
        }

        QString virhe;
        QDate alkupvm, loppupvm;
        if( !valinnainenPvm(parametrit, "alkupvm", alkupvm, virhe) ||
            !valinnainenPvm(parametrit, "loppupvm", loppupvm, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }
        if( alkupvm.isValid() && loppupvm.isValid() && alkupvm > loppupvm) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametri alkupvm ei voi olla loppupvm:n jälkeen.")));
            return;
        }

        int siirtyma = 0, raja = 200;
        if( !sivutus(parametrit, 200, 1000, siirtyma, raja, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }

        McpKutsu::Attribuutit attr{{"tili", QString::number(tilinumero)}};
        // SQLite: ?era=0 ei löydä mitään (eraid NULL) -> erittelemättömät suodatetaan itse
        if( eraId != 0)
            attr.append({"era", QString::number(eraId)});
        if( loppupvm.isValid())
            attr.append({"loppupvm", loppupvm.toString(Qt::ISODate)});

        const bool vastaavaa = onVastaavaa(tilinumero);
        const QJsonObject tiliJson{
            {"numero", tilinumero},
            {"nimi", tili.nimi()},
            {"erittelytapa", erittelytapaTeksti(tili.taseErittelyTapa())}
        };

        McpKutsu::hae("/viennit", attr,
            [valmis, eraId, vastaavaa, tiliJson, alkupvm, loppupvm, siirtyma, raja](const QVariant& vastaus) {
                valmis(McpTulos::ok(muodosta(vastaus, eraId, vastaavaa, tiliJson, alkupvm, loppupvm,
                                             siirtyma, raja)));
            },
            [valmis](const QString& virhe) {
                valmis(McpTulos::epaonnistui(virhe));
            });
    }

private:
    static QJsonObject muodosta(const QVariant& vastaus, int eraId, bool vastaavaa, const QJsonObject& tiliJson,
                                const QDate& alkupvm, const QDate& loppupvm, int siirtyma, int raja)
    {
        const QVariantList lista = vastaus.toList();
        QJsonArray rivit;
        qlonglong saldo = 0;
        qlonglong alkusaldo = 0;
        qlonglong debetYhteensa = 0;
        qlonglong kreditYhteensa = 0;
        int ohitettuja = 0;
        bool avausLoytyi = false;
        EraTieto era;
        era.id = eraId;

        for(const QVariant& item : lista) {
            const QVariantMap map = item.toMap();
            const bool eraKentta = map.contains("era") || map.contains("eraid");
            const VientiTieto v = lueVienti(map, vastaavaa);

            // Suodatus: era 0 -> vain erittelemättömät; muuten varmistetaan erä, jos se on vastauksessa
            if( eraId == 0 && v.eraId != 0)
                continue;
            if( eraId != 0 && eraKentta && v.eraId != eraId) {
                ohitettuja++;
                continue;
            }

            if( eraId != 0 && v.id == eraId) {
                avausLoytyi = true;
                era.avausTililla = true;
                era.pvm = v.pvm;
                era.tositeId = v.tositeId;
                era.tunnus = v.tunnus;
                era.selite = v.selite;
                era.kumppani = v.kumppani;
                era.kumppaniId = v.kumppaniId;
                era.alkuperainen = v.summa;
            } else if( eraId != 0 && !era.pvm.isValid() && !v.eraMap.isEmpty()) {
                era.pvm = paiva(v.eraMap.value("pvm"));
                era.tunnus = tunnusKartasta(v.eraMap, era.pvm);
            }

            saldo += v.summa;
            if( alkupvm.isValid() && v.pvm < alkupvm) {
                alkusaldo += v.summa;
                continue;
            }
            debetYhteensa += v.debet;
            kreditYhteensa += v.kredit;

            QJsonObject rivi;
            rivi.insert("vienti_id", v.id);
            if( v.tositeId)
                rivi.insert("tosite_id", v.tositeId);
            if( !v.tunnus.isEmpty())
                rivi.insert("tositetunniste", v.tunnus);
            rivi.insert("pvm", v.pvm.toString(Qt::ISODate));
            rivi.insert("selite", v.selite);
            if( !v.kumppani.isEmpty())
                rivi.insert("kumppani", v.kumppani);
            rivi.insert("debet", euroa(v.debet));
            rivi.insert("kredit", euroa(v.kredit));
            rivi.insert("summa", euroa(v.summa));
            rivi.insert("saldo", euroa(saldo));
            if( eraId != 0 && v.id == eraId)
                rivi.insert("avaa_eran", true);
            if( v.kohdennus) {
                rivi.insert("kohdennus", QJsonObject{
                    {"id", v.kohdennus},
                    {"nimi", McpApu::kohdennuksenNimi(v.kohdennus)}
                });
            }
            rivit.append(rivi);
        }

        QJsonObject tulos{
            {"tili", tiliJson},
            {"era_id", eraId},
            {"alkusaldo", euroa(alkusaldo)},
            {"saldo", euroa(saldo)},
            {"debet_yhteensa", euroa(debetYhteensa)},
            {"kredit_yhteensa", euroa(kreditYhteensa)},
            {"avoin", saldo != 0},
            {"viennit", McpApu::sivuta(rivit, siirtyma, raja)}
        };
        if( alkupvm.isValid())
            tulos.insert("alkupvm", alkupvm.toString(Qt::ISODate));
        if( loppupvm.isValid())
            tulos.insert("loppupvm", loppupvm.toString(Qt::ISODate));

        if( eraId != 0) {
            QJsonObject eraOlio;
            if( era.pvm.isValid()) eraOlio.insert("pvm", era.pvm.toString(Qt::ISODate));
            if( !era.tunnus.isEmpty()) eraOlio.insert("tositetunniste", era.tunnus);
            if( era.tositeId) eraOlio.insert("tosite_id", era.tositeId);
            if( !era.selite.isEmpty()) eraOlio.insert("selite", era.selite);
            if( !era.kumppani.isEmpty()) eraOlio.insert("kumppani", era.kumppani);
            if( era.kumppaniId) eraOlio.insert("kumppani_id", era.kumppaniId);
            if( avausLoytyi) eraOlio.insert("alkuperainen_summa", euroa(era.alkuperainen));
            const QString tyyppi = erityisEranTyyppi(eraId);
            if( !tyyppi.isEmpty()) eraOlio.insert("erityisera", tyyppi);
            tulos.insert("era", eraOlio);

            if( !avausLoytyi && tyyppi.isEmpty()) {
                tulos.insert("huomautus", rivit.isEmpty() && alkusaldo == 0
                    ? QObject::tr("Tilillä ei ole vientejä erällä %1. Tarkista era_id (työkalu tase_erat) ja tili.").arg(eraId)
                    : QObject::tr("Erän %1 avaavaa vientiä ei ole tällä tilillä (tai se on loppupvm:n jälkeen).").arg(eraId));
            }
        }
        if( ohitettuja)
            tulos.insert("ohitettuja_muun_eran_vienteja", ohitettuja);
        return tulos;
    }
};

} // namespace

void rekisteroiEraTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new TaseEratTyokalu);
    lista.append(new EranViennitTyokalu);
}
