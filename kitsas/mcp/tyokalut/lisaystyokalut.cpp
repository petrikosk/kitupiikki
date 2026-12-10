/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Lisäystyökalut (KIRJOITTAVAT):
 *   tosite_lisaa       uusi tosite (meno, tulo, siirto, muistio tai tiliote) ja liitteet paikallisista tiedostoista
 *   tiliote_kohdista   tiliotetositteen rivien vastavientien kohdistus avoimiin eriin tai tileille
 *
 * Tallennus tehdään Kitsaksen omalla Tosite-luokalla (mcp/tositemuokkaus.h) ja liitteet Kitsaksen
 * omalla liitemekanismilla (LiitteetModel::lisaa -> Tosite::tallenna -> Liite::tallenna), joten
 * tallennusmuoto on sama kuin käyttöliittymässä sekä pilvessä että SQLitessä.
 *
 * Tiliotteen muoto (selvitetty apuri/tiliote/*):
 *  - TilioteModel::lataa ryhmittelee tositteen viennit riveiksi: uusi rivi alkaa viennistä, joka on
 *    pankkitilillä eikä ole tyyppiä KIRJAUS, tai jonka tyyppi on VASTAKIRJAUS. Rivin ensimmäinen
 *    vienti on pankkivienti (tyyppi = rivityyppi + VASTAKIRJAUS), muut ovat vastavientejä.
 *  - TilioteKirjausRivi::viennit muodostaa vastaviennit ApuriRivi::viennit():llä (tyyppi = rivityyppi +
 *    KIRJAUS / ALVKIRJAUS …) ja lisää TaydennysViennit-luokan maksuperusteisen ALV:n tilitysviennit.
 *    Rivityyppi: erä > 0 -> SUORITUS, tasetili -> SIIRTO, menotili -> OSTO, tulotili -> MYYNTI.
 *  - Tässä käytetään SAMOJA luokkia (ApuriRivi, TaydennysViennit), joten tiliote avautuu
 *    tilioteapurissa samoin kuin käsin kohdistettu. Pankkiviennistä päivitetään vain tyyppi
 *    (rivityyppi), kuten apuri tekee; summa, päivä, tili, selite, kumppani, arkistotunnus säilyvät.
 *  - Tiliotteen rivinumero (rivi) = TilioteModelin kirjausrivin indeksi + 1 eli rivin järjestys
 *    tositteen vientilistassa (tallennusjärjestys). Ensisijainen tunniste on pankkivienti_id.
 *
 * Kulku: parametrit -> (lataus) -> erien ja kumppanien haku -> viennit -> esteet -> kuivaharjoitus
 * (oletus) tai McpVahvistusDialogi::kysy -> tuore data ja esteet uudelleen -> varmuuskopio ->
 * tallennus -> takaisinluku ja vertailu -> kp()->onni().
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"
#include "mcp/mcpvahvistusdialogi.h"
#include "mcp/tositemuokkaus.h"

#include "model/tosite.h"
#include "model/tositevienti.h"
#include "model/eramap.h"
#include "model/euro.h"
#include "apuri/apuririvi.h"
#include "apuri/tiliote/taydennysviennit.h"
#include "db/kirjanpito.h"
#include "db/asetusmodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tositetyyppimodel.h"
#include "db/verotyyppimodel.h"
#include "db/yhteysmodel.h"
#include "kitsas.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>
#include <QVariantMap>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <memory>

namespace {

// ---------------------------------------------------------------------------
// Vakiot ja yleiset apufunktiot
// ---------------------------------------------------------------------------

/** MCP-palvelimen aikaraja työkalulle (mcppalvelin.cpp) */
constexpr qint64 PALVELIMEN_AIKARAJA_MS = 120000;
/** Tämän jälkeen tallennusta ei enää aloiteta */
constexpr qint64 VIIMEINEN_KIRJOITUSHETKI_MS = 100000;
constexpr int MAKS_VIENTEJA = 200;
constexpr int MAKS_TILIOTERIVEJA = 300;
constexpr int MAKS_KOHDISTUKSIA = 100;
constexpr int MAKS_OSIA = 20;
constexpr int MAKS_LIITTEITA = 10;
constexpr qint64 MAKS_LIITTEET_YHTEENSA = 20LL * 1024 * 1024;

using Ptr = TositeMuokkaus::Ptr;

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

QString vaihtui()
{
    return QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu.");
}

bool annettu(const QJsonObject& o, const QString& avain)
{
    const QJsonValue arvo = o.value(avain);
    if( arvo.isUndefined() || arvo.isNull())
        return false;
    if( arvo.isString() && arvo.toString().trimmed().isEmpty())
        return false;
    return true;
}

bool totuus(const QJsonObject& o, const QString& avain, bool oletus)
{
    const QJsonValue arvo = o.value(avain);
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

bool kokonaisluku(const QJsonValue& arvo, int& tulos)
{
    if( arvo.isDouble()) {
        const double d = arvo.toDouble();
        if( !std::isfinite(d) || d != std::floor(d) || d < -2.0e9 || d > 2.0e9)
            return false;
        tulos = static_cast<int>(d);
        return true;
    }
    if( arvo.isString()) {
        bool ok = false;
        tulos = arvo.toString().trimmed().toInt(&ok);
        return ok;
    }
    return false;
}

bool desimaali(const QJsonValue& arvo, double& tulos)
{
    bool ok = arvo.isDouble();
    if( ok)
        tulos = arvo.toDouble();
    else if( arvo.isString())
        tulos = arvo.toString().trimmed().remove(' ').replace(',', '.').toDouble(&ok);
    return ok && std::isfinite(tulos);
}

/** Ei-negatiivinen euromäärä -> sentit */
bool rahaa(const QJsonValue& arvo, qlonglong& sentit)
{
    double euroa = 0.0;
    if( !desimaali(arvo, euroa) || euroa < 0.0 || euroa > 1.0e12)
        return false;
    sentit = qRound64(euroa * 100.0);
    return true;
}

/** Etumerkillinen euromäärä -> sentit */
bool etumerkillinen(const QJsonValue& arvo, qlonglong& sentit)
{
    double euroa = 0.0;
    if( !desimaali(arvo, euroa) || std::fabs(euroa) > 1.0e12)
        return false;
    sentit = qRound64(euroa * 100.0);
    return true;
}

QDate isoPvm(const QJsonValue& arvo)
{
    return QDate::fromString(arvo.toString().trimmed(), Qt::ISODate);
}

QString pvmTeksti(const QDate& pvm)
{
    return pvm.isValid() ? pvm.toString(QStringLiteral("dd.MM.yyyy")) : QString();
}

QString tiliTeksti(int tili)
{
    const QString nimi = McpApu::tilinNimi(tili);
    return nimi.isEmpty() ? QString::number(tili) : QStringLiteral("%1 %2").arg(tili).arg(nimi);
}

QString tallennusTeksti()
{
    return kp()->onkoPilvessa() ? QObject::tr("Kitsas-pilvi") : QObject::tr("paikallinen tiedosto");
}

QString kokoTeksti(qint64 tavua)
{
    if( tavua < 1024 * 1024)
        return QObject::tr("%1 kt").arg(tavua / 1024.0, 0, 'f', 1);
    return QObject::tr("%1 Mt").arg(tavua / (1024.0 * 1024.0), 0, 'f', 2);
}

QJsonArray tekstiLista(const QStringList& lista)
{
    return QJsonArray::fromStringList(lista);
}

QString kuivaharjoitusOhje(const QString& tyokalu)
{
    return QObject::tr("Mitään ei tallennettu. Näytä muutokset ja varoitukset käyttäjälle. Tallenna kutsumalla %1 uudelleen "
                       "TÄSMÄLLEEN samoilla parametreilla ja kuivaharjoitus=false; Kitsas pyytää silloin käyttäjältä vahvistuksen "
                       "omassa ikkunassaan (vastattava noin 90 sekunnin kuluessa).").arg(tyokalu);
}

/** Avoimen saldon muutos viennistä /erat-reitin etumerkein (vastaavaa D-K, muut K-D) */
qlonglong avoinVaikutus(const TositeVienti& v, int tili)
{
    const qlonglong dk = v.debetSnt() - v.kreditSnt();
    return QString::number(tili).startsWith('1') ? dk : -dk;
}

/** Kumppanikartta, jossa vain id ja nimi */
QVariantMap kumppaniPerus(const QVariantMap& kumppani)
{
    QVariantMap k;
    if( kumppani.value("id").toInt())
        k.insert("id", kumppani.value("id").toInt());
    if( !kumppani.value("nimi").toString().isEmpty())
        k.insert("nimi", kumppani.value("nimi").toString());
    return k;
}

// ---------------------------------------------------------------------------
// Operaatio (kirjanpidon vaihdon vahti, aika, valmis kerran)
// ---------------------------------------------------------------------------

struct Operaatio
{
    QElapsedTimer kello;
    McpValmis valmis;
    QString kirjanpito;
    YhteysModel* yhteys = nullptr;
    bool pilvi = false;
    std::shared_ptr<bool> vaihtui = std::make_shared<bool>(false);
    QMetaObject::Connection vahti;

    void lopeta(const McpTulos& tulos)
    {
        QObject::disconnect(vahti);
        valmis(tulos);
    }
    void virhe(const QString& teksti) { lopeta(McpTulos::epaonnistui(teksti)); }

    bool samaKirjanpito() const
    {
        return !*vaihtui && kp()->yhteysModel() && kp()->yhteysModel() == yhteys
               && kp()->asetukset()->nimi() == kirjanpito
               && kp()->onkoPilvessa() == pilvi;
    }
};
using OpPtr = std::shared_ptr<Operaatio>;

OpPtr aloitaOperaatio(McpValmis valmisFunktio)
{
    OpPtr op = std::make_shared<Operaatio>();
    op->kello.start();
    op->valmis = kerran(valmisFunktio);
    if( !kirjanpitoAuki()) {
        op->virhe(eiKirjanpitoa());
        return nullptr;
    }
    op->kirjanpito = kp()->asetukset()->nimi();
    op->yhteys = kp()->yhteysModel();
    op->pilvi = kp()->onkoPilvessa();
    std::shared_ptr<bool> vaihtuiLippu = op->vaihtui;
    op->vahti = QObject::connect(kp(), &Kirjanpito::tietokantaVaihtui, kp(), [vaihtuiLippu] { *vaihtuiLippu = true; });
    return op;
}

// ---------------------------------------------------------------------------
// Kohdistuksen osat (tiliotteen vastaviennit)
// ---------------------------------------------------------------------------

/** Yksi tilioterivin vastavienti (osa) */
struct Osa
{
    bool onSumma = false;   qlonglong summa = 0;     ///< senttiä rivin rahavirran suuntaan (+); - = vastakkainen
    int eraId = 0;                                   ///< > 0: kohdistus avoimeen erään
    int tili = 0;                                    ///< tilikohdistus (erällä: tarkistus)
    bool onEra = false;     int era = 0;             ///< tilikohdistuksen erä: 0 = ei erää, -1 = uusi erä
    bool onAlvkoodi = false; int alvkoodi = 0;
    bool onAlvprosentti = false; double alvprosentti = 0.0;
    bool onKohdennus = false; int kohdennus = 0;
    bool onSelite = false;  QString selite;
};

/** Onko oliossa kohdistusta (era_id, tili tai osat) */
bool onKohdistusta(const QJsonObject& o)
{
    return annettu(o, "era_id") || annettu(o, "tili") || o.value("osat").isArray();
}

bool lueOsa(const QJsonObject& o, bool summaPakollinen, Osa& s, QString& virhe, const QString& kuka)
{
    if( annettu(o, "era_id")) {
        int era = 0;
        if( !kokonaisluku(o.value("era_id"), era) || era < Kitsas::UUSI_ERA) {
            virhe = QObject::tr("%1: era_id pitää olla avoimen erän id (erän avaavan viennin id), 0 (ei erää) tai -1 (uusi erä).").arg(kuka);
            return false;
        }
        if( era > 0)
            s.eraId = era;
        else {
            s.onEra = true;
            s.era = era;
        }
    }
    if( annettu(o, "tili")) {
        if( !kokonaisluku(o.value("tili"), s.tili) || s.tili <= 0) {
            virhe = QObject::tr("%1: tili on virheellinen.").arg(kuka);
            return false;
        }
        if( !kp()->tilit()->tili(s.tili)) {
            virhe = QObject::tr("%1: tiliä %2 ei ole tilikartassa.").arg(kuka).arg(s.tili);
            return false;
        }
    }
    if( !s.eraId && !s.tili) {
        virhe = QObject::tr("%1: anna joko era_id (avoin erä) tai tili.").arg(kuka);
        return false;
    }
    if( annettu(o, "summa")) {
        if( !etumerkillinen(o.value("summa"), s.summa) || s.summa == 0) {
            virhe = QObject::tr("%1: summa pitää olla nollasta poikkeava euromäärä.").arg(kuka);
            return false;
        }
        s.onSumma = true;
    } else if( summaPakollinen) {
        virhe = QObject::tr("%1: summa puuttuu (osien summien pitää olla yhteensä rivin summa).").arg(kuka);
        return false;
    }
    if( annettu(o, "alvkoodi")) {
        if( !kokonaisluku(o.value("alvkoodi"), s.alvkoodi) || s.alvkoodi < 0 || s.alvkoodi >= AlvKoodi::ALVKIRJAUS) {
            virhe = QObject::tr("%1: alvkoodi pitää olla perusverokoodi 0–99 (esim. 21 = osto netto, 11 = myynti netto); "
                                "ALV-viennit muodostetaan automaattisesti kuten Kitsaksen tilioteapurissa.").arg(kuka);
            return false;
        }
        s.onAlvkoodi = true;
    }
    if( annettu(o, "alvprosentti")) {
        if( !desimaali(o.value("alvprosentti"), s.alvprosentti) || s.alvprosentti < 0.0 || s.alvprosentti > 100.0) {
            virhe = QObject::tr("%1: alvprosentti pitää olla 0–100.").arg(kuka);
            return false;
        }
        s.onAlvprosentti = true;
    }
    if( annettu(o, "kohdennus")) {
        if( !kokonaisluku(o.value("kohdennus"), s.kohdennus) || s.kohdennus < 0) {
            virhe = QObject::tr("%1: kohdennus pitää olla kohdennuksen id.").arg(kuka);
            return false;
        }
        s.onKohdennus = true;
    }
    if( o.contains("selite") && !o.value("selite").isNull()) {
        if( !o.value("selite").isString()) {
            virhe = QObject::tr("%1: selite pitää olla teksti.").arg(kuka);
            return false;
        }
        s.selite = o.value("selite").toString().trimmed().left(1024);
        s.onSelite = !s.selite.isEmpty();
    }
    if( s.eraId && (s.onAlvkoodi || s.onAlvprosentti || s.onKohdennus || s.onEra)) {
        virhe = QObject::tr("%1: avoimeen erään kohdistettaessa ei anneta alvkoodia, alvprosenttia eikä kohdennusta "
                            "(ne ovat laskun tositteella).").arg(kuka);
        return false;
    }
    return true;
}

/** Lukee kohdistuksen: osat[] tai suoraan oliosta (yksi osa, summa = koko rivi) */
bool lueKohdistus(const QJsonObject& o, QList<Osa>& osat, QString& virhe, const QString& kuka)
{
    if( o.value("osat").isArray()) {
        if( annettu(o, "era_id") || annettu(o, "tili")) {
            virhe = QObject::tr("%1: anna joko osat tai era_id/tili, ei molempia.").arg(kuka);
            return false;
        }
        const QJsonArray taulu = o.value("osat").toArray();
        if( taulu.isEmpty() || taulu.size() > MAKS_OSIA) {
            virhe = QObject::tr("%1: osia pitää olla 1–%2.").arg(kuka).arg(MAKS_OSIA);
            return false;
        }
        for(int i = 0; i < taulu.size(); i++) {
            if( !taulu.at(i).isObject()) {
                virhe = QObject::tr("%1: osat[%2] pitää olla olio.").arg(kuka).arg(i);
                return false;
            }
            Osa s;
            if( !lueOsa(taulu.at(i).toObject(), true, s, virhe, QObject::tr("%1: osat[%2]").arg(kuka).arg(i)))
                return false;
            osat.append(s);
        }
        return true;
    }
    Osa s;
    QJsonObject kopio = o;
    kopio.remove("summa");     // rivin summa ei ole osan summa
    if( !lueOsa(kopio, false, s, virhe, kuka))
        return false;
    osat.append(s);
    return true;
}

// ---------------------------------------------------------------------------
// Erien haku
// ---------------------------------------------------------------------------

struct EraTieto
{
    int id = 0;
    int tili = 0;
    QString selite;
    QVariantMap kumppani;
    bool avoin = false;          ///< löytyi avoimien erien listalta (/erat?tili=)
    qlonglong avoinSnt = 0;      ///< avoin saldo /erat-reitin etumerkein
    QVariantList tositeViennit;  ///< erän avaavan tositteen viennit (TaydennysViennit)
    int tositeId = 0;
    QString tunnus;
};
using EraValmis = std::function<void(const QMap<int, EraTieto>& erat, const QStringList& esteet, const QString& virhe)>;

/**
 * Hakee erät: GET /tositteet?vienti=ID (erän avaava tosite viennteineen, kuten TilioteModel::tilaaAlkuperaisTosite)
 * ja GET /erat?tili=N (avoimet erät ja niiden saldot, kuten erän valinnassa).
 */
void haeErat(const QList<int>& eraIdt, EraValmis valmis)
{
    QList<int> idt;
    for(int id : eraIdt)
        if( id > 0 && !idt.contains(id)) idt.append(id);
    if( idt.isEmpty()) {
        valmis(QMap<int, EraTieto>(), QStringList(), QString());
        return;
    }
    auto tulos = std::make_shared<QMap<int, EraTieto>>();
    auto esteet = std::make_shared<QStringList>();

    McpKokoaja* kokoaja = new McpKokoaja(static_cast<int>(idt.size()),
        [idt, tulos, esteet, valmis](const QList<QVariant>& vastaukset) {
            QList<int> tilit;
            for(int i = 0; i < idt.size(); i++) {
                const int eraId = idt.at(i);
                const QVariantMap tosite = vastaukset.value(i).toMap();
                QVariantMap vienti;
                for(const auto& v : tosite.value("viennit").toList()) {
                    if( v.toMap().value("id").toInt() == eraId) {
                        vienti = v.toMap();
                        break;
                    }
                }
                if( vienti.isEmpty() || !tosite.value("id").toInt()) {
                    *esteet << QObject::tr("Erää %1 ei löydy. Anna erän avaavan viennin id (era_id).").arg(eraId);
                    continue;
                }
                const TositeVienti tv(vienti);
                if( tv.eraId() != eraId) {
                    *esteet << QObject::tr("Vienti %1 ei avaa tase-erää (sen erä on %2). Anna erän avaavan viennin id.")
                                   .arg(eraId).arg(tv.eraId());
                    continue;
                }
                if( tosite.value("tila").toInt() < Tosite::KIRJANPIDOSSA) {
                    *esteet << QObject::tr("Erän %1 tosite ei ole kirjanpidossa.").arg(eraId);
                    continue;
                }
                Tili* tili = kp()->tilit()->tili(tv.tili());
                if( !tili || !tili->eritellaankoTase()) {
                    *esteet << QObject::tr("Erän %1 tilillä %2 ei ole tase-erittelyä.").arg(eraId).arg(tv.tili());
                    continue;
                }
                EraTieto e;
                e.id = eraId;
                e.tili = tv.tili();
                e.selite = tv.selite();
                e.kumppani = kumppaniPerus(tv.kumppaniMap());
                e.tositeViennit = tosite.value("viennit").toList();
                e.tositeId = tosite.value("id").toInt();
                e.tunnus = kp()->tositeTunnus(tosite.value("tunniste").toInt(), tosite.value("pvm").toDate(),
                                              tosite.value("sarja").toString());
                tulos->insert(eraId, e);
                if( !tilit.contains(e.tili)) tilit.append(e.tili);
            }
            if( tilit.isEmpty()) {
                valmis(*tulos, *esteet, QString());
                return;
            }
            McpKokoaja* toinen = new McpKokoaja(static_cast<int>(tilit.size()),
                [tilit, tulos, esteet, valmis](const QList<QVariant>& listat) {
                    for(int j = 0; j < tilit.size(); j++) {
                        for(const auto& item : listat.value(j).toList()) {
                            const QVariantMap map = item.toMap();
                            const int id = map.value("id").toInt();
                            if( !tulos->contains(id) || tulos->value(id).tili != tilit.at(j))
                                continue;
                            EraTieto& e = (*tulos)[id];
                            e.avoin = true;
                            e.avoinSnt = EraMap(map).saldo().cents();
                            if( !map.value("selite").toString().isEmpty())
                                e.selite = map.value("selite").toString();
                            const QVariantMap k = kumppaniPerus(map.value("kumppani").toMap());
                            if( !k.isEmpty())
                                e.kumppani = k;
                        }
                    }
                    valmis(*tulos, *esteet, QString());
                },
                [valmis](const QString& virhe) {
                    valmis(QMap<int, EraTieto>(), QStringList(), QObject::tr("Avoimien erien haku epäonnistui: %1").arg(virhe));
                });
            for(int j = 0; j < tilit.size(); j++)
                McpKutsu::hae(QStringLiteral("/erat"), McpKutsu::Attribuutit{qMakePair(QStringLiteral("tili"), QString::number(tilit.at(j)))},
                              toinen->okIndeksille(j), toinen->virheFunktio());
        },
        [valmis](const QString& virhe) {
            valmis(QMap<int, EraTieto>(), QStringList(), QObject::tr("Erän haku epäonnistui: %1").arg(virhe));
        });
    for(int i = 0; i < idt.size(); i++)
        McpKutsu::hae(QStringLiteral("/tositteet"), McpKutsu::Attribuutit{qMakePair(QStringLiteral("vienti"), QString::number(idt.at(i)))},
                      kokoaja->okIndeksille(i), kokoaja->virheFunktio());
}

QJsonObject eraJson(const EraTieto& e)
{
    QJsonObject o;
    o.insert("era_id", e.id);
    o.insert("tili", e.tili);
    o.insert("tili_nimi", McpApu::tilinNimi(e.tili));
    o.insert("selite", e.selite);
    if( !e.tunnus.isEmpty()) o.insert("tosite", e.tunnus);
    if( !e.kumppani.value("nimi").toString().isEmpty()) o.insert("kumppani", e.kumppani.value("nimi").toString());
    return o;
}

// ---------------------------------------------------------------------------
// Tiliotteen vastavientien muodostus (kuten TilioteKirjausRivi::viennit)
// ---------------------------------------------------------------------------

/** Rivityyppi kuten TilioteKirjausRivi::paivitaTyyppi (ensimmäisen osan erän / tilin mukaan) */
TositeVienti::VientiTyyppi rivinTyyppi(const Osa& eka)
{
    if( eka.eraId > 0)
        return TositeVienti::SUORITUS;
    Tili* tili = kp()->tilit()->tili(eka.tili);
    if( !tili)
        return TositeVienti::TUNTEMATON;
    if( tili->onko(TiliLaji::TASE))
        return TositeVienti::SIIRTO;
    if( tili->onko(TiliLaji::MENO))
        return TositeVienti::OSTO;
    if( tili->onko(TiliLaji::TULO))
        return TositeVienti::MYYNTI;
    return TositeVienti::TUNTEMATON;
}

/** Tilin oletus-ALV-prosentti päivälle kuten TilioteKirjausRivi (24 -> yleinen, 14 -> keskimmäinen) */
double oletusAlvProsentti(const Tili* tili, const QDate& pvm)
{
    const double p = tili->alvprosentti();
    if( qFuzzyCompare(p, 24.0))
        return yleinenAlv(pvm) / 100.0;
    if( qFuzzyCompare(p, 14.0))
        return keskimainenAlv(pvm) / 100.0;
    return p;
}

struct RivinKohdistus
{
    TositeVienti::VientiTyyppi rivityyppi = TositeVienti::TUNTEMATON;
    QList<TositeVienti> viennit;     ///< vastaviennit
    QStringList varoitukset;
};

/**
 * Muodostaa rivin vastaviennit Kitsaksen ApuriRivi::viennit():llä ja TaydennysViennit-luokalla.
 * pankki = rivin pankkivienti (sen summa ratkaisee suunnan); osien summa = rivin summa (itseisarvo).
 */
bool laskeVastaviennit(const TositeVienti& pankki, QList<Osa> osat, const QMap<int, EraTieto>& erat,
                       RivinKohdistus& tulos, QString& virhe, const QString& kuka)
{
    const qlonglong rivinSumma = pankki.debetSnt() - pankki.kreditSnt();
    if( rivinSumma == 0) {
        virhe = QObject::tr("%1: rivin summa on 0.").arg(kuka);
        return false;
    }
    if( osat.isEmpty()) {
        virhe = QObject::tr("%1: kohdistus puuttuu.").arg(kuka);
        return false;
    }
    const bool plusOnKredit = rivinSumma > 0;     // rahaa tulee tilille -> vastavienti kreditiin
    const qlonglong itseisarvo = rivinSumma > 0 ? rivinSumma : -rivinSumma;
    if( osat.size() == 1 && !osat.first().onSumma) {
        osat[0].summa = itseisarvo;
        osat[0].onSumma = true;
    }
    qlonglong osatYhteensa = 0;
    for(const auto& osa : osat)
        osatYhteensa += osa.summa;
    if( rivinSumma < 0 && osatYhteensa == rivinSumma) {
        // Osat annettu tiliote-työkalun tapaan rivin etumerkillä (kredit - debet): käännetään rivin suuntaan
        for(auto& osa : osat)
            osa.summa = -osa.summa;
        osatYhteensa = -osatYhteensa;
    }
    if( osatYhteensa != itseisarvo) {
        virhe = QObject::tr("%1: osien summa %2 ei vastaa rivin summaa %3 (osien summat annetaan rivin rahavirran suuntaan "
                            "positiivisina, vastakkaiset negatiivisina).")
                    .arg(kuka, McpVahvistusDialogi::euroa(osatYhteensa), McpVahvistusDialogi::euroa(itseisarvo));
        return false;
    }

    tulos.rivityyppi = rivinTyyppi(osat.first());
    const QDate pvm = pankki.pvm();
    const QString otsikko = pankki.selite();
    const QVariantMap pankinKumppani = pankki.kumppaniMap();
    const bool alvVelvollinen = kp()->onkoAlvVelvollinen(pvm);

    for(int i = 0; i < osat.size(); i++) {
        const Osa& osa = osat.at(i);
        const QString osaKuka = osat.size() > 1 ? QObject::tr("%1, osa %2").arg(kuka).arg(i + 1) : kuka;
        ApuriRivi rivi;
        QVariantMap kumppani = pankinKumppani;

        if( osa.eraId > 0) {
            if( !erat.contains(osa.eraId)) {
                virhe = QObject::tr("%1: erää %2 ei löytynyt.").arg(osaKuka).arg(osa.eraId);
                return false;
            }
            const EraTieto e = erat.value(osa.eraId);
            if( osa.tili && osa.tili != e.tili) {
                virhe = QObject::tr("%1: erä %2 on tilillä %3, ei tilillä %4.").arg(osaKuka).arg(e.id).arg(e.tili).arg(osa.tili);
                return false;
            }
            if( e.tili == pankki.tili()) {
                virhe = QObject::tr("%1: erä on tiliotteen pankkitilillä.").arg(osaKuka);
                return false;
            }
            // Kuten TilioteKirjaaja (Maksu-välilehti): erän tili, erä, selite erältä, summa bruttona
            rivi.setTili(e.tili);
            rivi.setEra(EraMap(e.id));
            rivi.setSelite(osa.onSelite ? osa.selite : e.selite);
            rivi.setBrutto(Euro::fromCents(osa.summa));
            if( !e.kumppani.isEmpty())
                kumppani = e.kumppani;
        } else {
            Tili* tili = kp()->tilit()->tili(osa.tili);
            if( !tili) {
                virhe = QObject::tr("%1: tiliä %2 ei ole.").arg(osaKuka).arg(osa.tili);
                return false;
            }
            if( tili->numero() == pankki.tili()) {
                virhe = QObject::tr("%1: vastavienti ei voi olla tiliotteen omalla pankkitilillä %2.").arg(osaKuka).arg(tili->numero());
                return false;
            }
            rivi.setTili(tili->numero());
            rivi.setKohdennus(osa.onKohdennus ? osa.kohdennus : tili->luku("kohdennus"));

            // Tase-erittelytilillä oletuksena uusi erä (kuten TilioteKirjaaja / EraCombo::valitseUusiEra)
            const int era = osa.onEra ? osa.era : (tili->eritellaankoTase() ? static_cast<int>(Kitsas::UUSI_ERA) : 0);
            if( era && !tili->eritellaankoTase()) {
                virhe = QObject::tr("%1: tilillä %2 ei ole tase-erittelyä, joten erää ei voi antaa.").arg(osaKuka).arg(tili->numero());
                return false;
            }
            rivi.setEra(era ? EraMap(era) : EraMap());

            int koodi = AlvKoodi::EIALV;
            double prosentti = 0.0;
            if( osa.onAlvkoodi) {
                koodi = osa.alvkoodi;
                prosentti = osa.onAlvprosentti ? osa.alvprosentti : oletusAlvProsentti(tili, pvm);
            } else if( alvVelvollinen && tili->onko(TiliLaji::TULOS)) {
                // Kuten TilioteKirjausRivi: tulostilin oletus-ALV
                koodi = tili->alvlaji();
                prosentti = osa.onAlvprosentti ? osa.alvprosentti : oletusAlvProsentti(tili, pvm);
            }
            if( koodi != AlvKoodi::EIALV && !alvVelvollinen) {
                virhe = QObject::tr("%1: kirjanpito ei ole arvonlisäverovelvollinen päivänä %2; anna alvkoodi 0.").arg(osaKuka, pvmTeksti(pvm));
                return false;
            }
            if( koodi >= AlvKoodi::ALVKIRJAUS) {
                virhe = QObject::tr("%1: tilin %2 ALV-laji %3 ei sovellu tiliotteelle; anna alvkoodi.").arg(osaKuka).arg(tili->numero()).arg(koodi);
                return false;
            }
            if( koodi != AlvKoodi::EIALV && !kp()->alvTyypit()->nollaTyyppi(koodi) && prosentti <= 0.0) {
                virhe = QObject::tr("%1: alvprosentti puuttuu ALV-koodille %2.").arg(osaKuka).arg(koodi);
                return false;
            }
            rivi.setAlvkoodi(koodi);
            rivi.setAlvprosentti(prosentti);
            if( tili->onko(TiliLaji::TASAERAPOISTO))
                rivi.setPoistoaika(tili->luku("tasaerapoisto") / 12 * 12);
            if( osa.onSelite)
                rivi.setSelite(osa.selite);
            // Kuten TilioteKirjausRivi (tuonti) ja TilioteKirjaaja: brutto, paitsi käänteisen ALV:n koodeilla netto
            if( rivi.naytaBrutto() || rivi.alvkoodi() == AlvKoodi::EIALV)
                rivi.setBrutto(Euro::fromCents(osa.summa));
            else
                rivi.setNetto(Euro::fromCents(osa.summa));
        }

        const QVariantList lista = rivi.viennit(tulos.rivityyppi, plusOnKredit, otsikko, kumppani, pvm);
        if( lista.isEmpty()) {
            virhe = QObject::tr("%1: vastavientejä ei muodostunut.").arg(osaKuka);
            return false;
        }
        for(const auto& item : lista)
            tulos.viennit.append(TositeVienti(item.toMap()));
    }

    // Maksuperusteisen ALV:n tilitysviennit ensimmäisen osan erälle, kuten TilioteKirjausRivi::viennit
    if( osat.first().eraId > 0) {
        TaydennysViennit taydennys(kp());
        taydennys.asetaEra(osat.first().eraId, erat.value(osat.first().eraId).tositeViennit);
        QVariantList omat;
        omat.append(QVariant(static_cast<const QVariantMap&>(pankki)));
        for(const auto& v : tulos.viennit)
            omat.append(QVariant(static_cast<const QVariantMap&>(v)));
        const QList<TositeVienti> lisat = taydennys.viennit(omat);
        if( !lisat.isEmpty()) {
            tulos.viennit.append(lisat);
            tulos.varoitukset << QObject::tr("%1: lisätty maksuperusteisen ALV:n tilitysviennit (kuten Kitsaksen tilioteapurissa).").arg(kuka);
        }
    }

    qlonglong saldo = rivinSumma;
    for(const auto& v : tulos.viennit)
        saldo += v.debetSnt() - v.kreditSnt();
    if( saldo != 0) {
        virhe = QObject::tr("%1: vastaviennit eivät täsmää rivin summaan (erotus %2).").arg(kuka, McpVahvistusDialogi::euroa(saldo));
        return false;
    }
    return true;
}

/**
 * Erien saldotarkistus: avoin, riittävä saldo (varoitus ylityksestä), sama erä useasti.
 * poistuvat = tallennettavalta tositteelta poistuvien vientien vaikutus eriin (jo /erat-saldossa).
 * vaadiAvoin = erän pitää olla avoin (tiliote), muuten vain varoitus.
 */
QJsonArray tarkistaEraSaldot(const QMap<int, EraTieto>& erat, const QMap<int, qlonglong>& poistuvat,
                             const QList<TositeVienti>& uudet, bool vaadiAvoin,
                             QStringList& esteet, QStringList& varoitukset)
{
    QMap<int, qlonglong> muutos;
    QMap<int, int> kerrat;
    for(const auto& v : uudet) {
        const int era = v.eraId();
        if( era > 0 && erat.contains(era) && v.tili() == erat.value(era).tili) {
            muutos[era] += avoinVaikutus(v, v.tili());
            kerrat[era] += 1;
        }
    }
    QJsonArray lista;
    for(auto it = muutos.constBegin(); it != muutos.constEnd(); ++it) {
        const EraTieto e = erat.value(it.key());
        const qlonglong poistuva = poistuvat.value(e.id);
        const qlonglong ennen = (e.avoin ? e.avoinSnt : 0) - poistuva;
        const qlonglong jalkeen = ennen + it.value();
        const QString nimi = QObject::tr("Erä %1 (%2%3)").arg(e.id).arg(e.selite,
                                 e.tunnus.isEmpty() ? QString() : QStringLiteral(", %1").arg(e.tunnus));
        if( !e.avoin && poistuva == 0) {
            if( vaadiAvoin)
                esteet << QObject::tr("%1 ei ole avoin (avoin saldo 0 tai erää ei ole tilillä %2).").arg(nimi).arg(e.tili);
            else
                varoitukset << QObject::tr("%1 ei ole avoin; kohdistus jättää sen avoimeksi %2.").arg(nimi, McpVahvistusDialogi::euroa(jalkeen));
        } else if( ennen != 0 && jalkeen != 0 && ((jalkeen > 0) != (ennen > 0))) {
            varoitukset << QObject::tr("%1: kohdistus %2 ylittää avoimen saldon %3; erä jää vastakkaismerkkiseksi (%4).")
                               .arg(nimi, McpVahvistusDialogi::euroa(-it.value()), McpVahvistusDialogi::euroa(ennen),
                                    McpVahvistusDialogi::euroa(jalkeen));
        } else if( std::llabs(jalkeen) > std::llabs(ennen)) {
            varoitukset << QObject::tr("%1: kohdistus kasvattaa erän avointa saldoa %2 -> %3. Tarkista suunta.")
                               .arg(nimi, McpVahvistusDialogi::euroa(ennen), McpVahvistusDialogi::euroa(jalkeen));
        }
        if( kerrat.value(e.id) > 1)
            varoitukset << QObject::tr("%1: samaan erään kohdistetaan %2 kertaa tässä kutsussa.").arg(nimi).arg(kerrat.value(e.id));

        QJsonObject o = eraJson(e);
        o.insert("avoin_ennen", McpApu::sentitEuroiksi(ennen));
        o.insert("avoin_jalkeen", McpApu::sentitEuroiksi(jalkeen));
        o.insert("kohdistuksia", kerrat.value(e.id));
        lista.append(o);
    }
    return lista;
}

/** Erämuutokset TositeMuokkaus::tarkistaErat-funktiolle uusista vienneistä */
void lisaaEraMuutokset(const QList<TositeVienti>& viennit, QList<TositeMuokkaus::EraMuutos>& muutokset)
{
    for(const auto& v : viennit) {
        if( !v.eraId() || v.id())
            continue;
        TositeMuokkaus::EraMuutos e;
        e.uusiTili = v.tili();
        e.uusiEra = v.eraId();
        muutokset.append(e);
    }
}

// ---------------------------------------------------------------------------
// Tiliotteen rivit (TilioteModel::lataa)
// ---------------------------------------------------------------------------

struct OteRivi
{
    int numero = 0;              ///< 1..n
    QList<int> indeksit;         ///< vientilistan indeksit
    int pankkiIndeksi = -1;      ///< pankkiviennin indeksi (-1 = rivillä ei pankkivientiä)
};

QList<OteRivi> ryhmitteleTiliote(const QList<TositeVienti>& viennit, int pankkitili)
{
    QList<OteRivi> rivit;
    OteRivi nykyinen;
    for(int i = 0; i < viennit.size(); i++) {
        const TositeVienti& v = viennit.at(i);
        const int t = v.tyyppi();
        const bool alkaa = (v.tili() == pankkitili && v.tili() && t % 100 != TositeVienti::KIRJAUS)
                           || t % 100 == TositeVienti::VASTAKIRJAUS;
        if( alkaa && !nykyinen.indeksit.isEmpty()) {
            rivit.append(nykyinen);
            nykyinen = OteRivi();
        }
        nykyinen.indeksit.append(i);
    }
    if( !nykyinen.indeksit.isEmpty())
        rivit.append(nykyinen);

    for(int r = 0; r < rivit.size(); r++) {
        rivit[r].numero = r + 1;
        const int eka = rivit.at(r).indeksit.first();
        const TositeVienti& v = viennit.at(eka);
        // TilioteKirjausRivi::lisaaVienti: VASTAKIRJAUS tai tyypitön pankkitilin vienti
        if( v.tyyppi() % 100 == TositeVienti::VASTAKIRJAUS || (!v.tyyppi() && v.tili() == pankkitili))
            rivit[r].pankkiIndeksi = eka;
    }
    return rivit;
}

QJsonObject oteRiviJson(const OteRivi& r, const QList<TositeVienti>& viennit)
{
    QJsonObject o;
    o.insert("rivi", r.numero);
    if( r.pankkiIndeksi >= 0) {
        const TositeVienti& p = viennit.at(r.pankkiIndeksi);
        o.insert("pankkivienti_id", p.id());
        o.insert("pvm", p.pvm().toString(Qt::ISODate));
        o.insert("summa", McpApu::sentitEuroiksi(p.debetSnt() - p.kreditSnt()));
        if( !p.kumppaniNimi().isEmpty()) o.insert("saaja_maksaja", p.kumppaniNimi());
        if( !p.selite().isEmpty()) o.insert("selite", p.selite());
        if( !p.viite().isEmpty()) o.insert("viite", p.viite());
        if( !p.arkistotunnus().isEmpty()) o.insert("arkistotunnus", p.arkistotunnus());
    }
    return o;
}

/** Satunnainen arkistotunnus kuten TilioteKirjausRivi::pseudoarkistotunnus */
QString pseudoarkistotunnus(int indeksi)
{
    const QString merkit = QStringLiteral("abcdefghijklmnopqrstuvwxyz0123456789");
    QString tunnus = QStringLiteral("@%1-%2-")
                         .arg(indeksi, 4, 10, QChar('0'))
                         .arg(QDateTime::currentMSecsSinceEpoch(), 12, 16, QChar('0'));
    for(int i = 0; i < 16; ++i)
        tunnus.append(merkit.at(QRandomGenerator::global()->bounded(static_cast<int>(merkit.length()) - 1)));
    return tunnus;
}

QString rivityyppiTeksti(int tyyppi)
{
    switch (tyyppi) {
    case TositeVienti::SUORITUS: return QObject::tr("maksu (erä)");
    case TositeVienti::SIIRTO: return QObject::tr("siirto");
    case TositeVienti::OSTO: return QObject::tr("meno");
    case TositeVienti::MYYNTI: return QObject::tr("tulo");
    default: return QObject::tr("tuntematon");
    }
}

// ---------------------------------------------------------------------------
// Vahvistus ja tallennus (yksi tosite)
// ---------------------------------------------------------------------------

using EnnenTallennusta = std::function<bool(QString& virhe)>;

struct Tallennusajo
{
    OpPtr op;
    Ptr m;
    QString tyokalu;
    QJsonObject esikatselu;
    EnnenTallennusta ennen;
    QString varmuuskopio;
};
using AjoPtr = std::shared_ptr<Tallennusajo>;

McpVahvistus perusVahvistus(const QString& otsikko, const QString& johdanto, const QString& nappi)
{
    McpVahvistus v;
    v.ikkunanOtsikko = otsikko;
    v.johdanto = johdanto;
    v.tiedot.append(qMakePair(QObject::tr("Kirjanpito"), kp()->asetukset()->nimi()));
    v.tiedot.append(qMakePair(QObject::tr("Tallennus"), tallennusTeksti()));
    v.hyvaksyNappi = nappi;
    return v;
}

QString summaTeksti(const Ptr& m)
{
    return QObject::tr("Debet yhteensä %1, kredit yhteensä %2.")
        .arg(McpVahvistusDialogi::euroa(m->debetSnt()), McpVahvistusDialogi::euroa(m->kreditSnt()));
}

void epaonnistuiTallennettu(AjoPtr a, const QString& syy)
{
    qWarning() << "MCP:" << a->tyokalu << "tallennus keskeytyi:" << syy;
    emit kp()->onni(QObject::tr("MCP: tallennus keskeytyi"), Kirjanpito::Stop);
    QString teksti = syy;
    if( !a->varmuuskopio.isEmpty())
        teksti += QObject::tr("\nAlkuperäiset tiedot on varmuuskopioitu: %1").arg(QDir::toNativeSeparators(a->varmuuskopio));
    a->op->virhe(teksti);
}

void tallenna(AjoPtr a)
{
    const qint64 kulunut = a->op->kello.elapsed();
    if( kulunut > VIIMEINEN_KIRJOITUSHETKI_MS) {
        a->op->virhe(QObject::tr("Työkalun aikaraja lähestyi, joten mitään ei tallennettu. Kutsu työkalua uudelleen."));
        return;
    }
    const bool liitteita = !a->m->lisattavatLiitteet().isEmpty();
    const int aikaraja = static_cast<int>(std::clamp<qint64>(PALVELIMEN_AIKARAJA_MS - kulunut - 6000, 5000,
                                                             liitteita ? 100000 : 45000));
    const Ptr m = a->m;
    const QVariantMap odotettu = m->tallennettava();
    const int tila = m->alkuperainenTila();
    const int liitteitaOdotetaan = m->onkoUusi()
            ? static_cast<int>(m->lisattavatLiitteet().size())
            : static_cast<int>(m->alkuperainen().value("liitteet").toList().size() + m->lisattavatLiitteet().size());
    const QString tunnusEnnen = m->onkoUusi() ? QString() : m->tunnus();

    m->tallenna([a, odotettu, tila, liitteitaOdotetaan, tunnusEnnen](const TositeMuokkaus::Tallennettu& r, const QString& virhe) {
        if( !virhe.isEmpty()) {
            epaonnistuiTallennettu(a, virhe);
            return;
        }
        QJsonObject o;
        o.insert("id", r.id);
        if( !tunnusEnnen.isEmpty()) o.insert("tunnus_ennen", tunnusEnnen);
        o.insert("tunnus", kp()->tositeTunnus(r.tunniste, r.pvm, r.sarja));
        o.insert("tunniste", r.tunniste);
        if( !r.sarja.isEmpty()) o.insert("sarja", r.sarja);
        o.insert("pvm", r.pvm.toString(Qt::ISODate));
        o.insert("tila", r.tila);
        o.insert("tila_nimi", Tosite::tilateksti(r.tila));

        McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(r.id), McpKutsu::Attribuutit(),
            [a, o, odotettu, tila, liitteitaOdotetaan](const QVariant& vastaus) {
                const QVariantMap luettu = vastaus.toMap();
                QJsonObject tosite = o;
                QJsonArray liitteet;
                for(const auto& l : luettu.value("liitteet").toList()) {
                    const QVariantMap lm = l.toMap();
                    QJsonObject lo;
                    lo.insert("liite_id", lm.value("id").toInt());
                    lo.insert("nimi", lm.value("nimi").toString());
                    if( !lm.value("tyyppi").toString().isEmpty()) lo.insert("tyyppi", lm.value("tyyppi").toString());
                    liitteet.append(lo);
                }
                if( !liitteet.isEmpty()) tosite.insert("liitteet", liitteet);

                const QStringList poikkeamat = TositeMuokkaus::vertaaTallennettuun(odotettu, tila, luettu, liitteitaOdotetaan);
                if( !poikkeamat.isEmpty()) {
                    epaonnistuiTallennettu(a, QObject::tr("Tosite tallennettiin (id %1), mutta takaisin luettu tosite poikkeaa odotetusta:\n- %2\n"
                                                          "Tarkista tosite Kitsaksessa.")
                                                  .arg(o.value("id").toInt()).arg(poikkeamat.join(QStringLiteral("\n- "))));
                    return;
                }
                qInfo() << "MCP:" << a->tyokalu << "tallensi tositteen" << o.value("id").toInt() << "varmuuskopio" << a->varmuuskopio;
                emit kp()->onni(QObject::tr("MCP: tosite tallennettu"), Kirjanpito::Onnistui);

                QJsonObject tulos = a->esikatselu;
                tulos.remove("kuivaharjoitus");
                tulos.remove("ohje");
                tulos.insert("tallennettu", true);
                tulos.insert("tallennettu_tosite", tosite);
                tulos.insert("tarkistus", QObject::tr("Tallennettu tosite luettiin takaisin ja se vastaa tallennettua."));
                if( !a->varmuuskopio.isEmpty())
                    tulos.insert("varmuuskopio", QDir::toNativeSeparators(a->varmuuskopio));
                a->op->lopeta(McpTulos::ok(tulos));
            },
            [a, o](const QString& virhe) {
                epaonnistuiTallennettu(a, QObject::tr("Tosite tallennettiin (id %1, %2), mutta sen takaisinluku tarkistusta varten epäonnistui: %3")
                                              .arg(o.value("id").toInt()).arg(o.value("tunnus").toString(), virhe));
            });
    }, aikaraja);
}

/** Hyväksynnän jälkeen: kirjanpito, aika, tuore data, esteet, liitteet, varmuuskopio -> tallennus */
void tarkistaJaTallenna(AjoPtr a)
{
    if( !a->op->samaKirjanpito() || !a->m->samaKirjanpito()) {
        a->op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui vahvistuksen aikana. Mitään ei tallennettu."));
        return;
    }
    if( a->op->kello.elapsed() > VIIMEINEN_KIRJOITUSHETKI_MS) {
        a->op->virhe(QObject::tr("Aikaraja ylittyi ennen tallennusta. Mitään ei tallennettu; kutsu työkalua uudelleen."));
        return;
    }

    auto jatka = [a]() {
        if( !a->op->samaKirjanpito() || !a->m->samaKirjanpito()) {
            a->op->virhe(vaihtui());
            return;
        }
        const QStringList esteet = a->m->esteet();
        if( !esteet.isEmpty()) {
            a->op->virhe(QObject::tr("Tilanne muuttui vahvistuksen aikana, eikä mitään tallennettu:\n- %1")
                             .arg(esteet.join(QStringLiteral("\n- "))));
            return;
        }
        if( a->ennen) {
            QString virhe;
            if( !a->ennen(virhe)) {
                a->op->virhe(virhe + QObject::tr(" Mitään ei tallennettu."));
                return;
            }
        }
        QJsonObject sisalto;
        sisalto.insert("tositteet", QJsonArray{ a->m->varmuuskopioJson() });
        sisalto.insert("pyydetyt_muutokset", a->esikatselu);
        QString polku, virhe;
        if( !TositeMuokkaus::kirjoitaVarmuuskopio(a->tyokalu, sisalto, polku, virhe)) {
            a->op->virhe(virhe + QObject::tr(" Mitään ei tallennettu ilman varmuuskopiota."));
            return;
        }
        a->varmuuskopio = polku;
        tallenna(a);
    };

    if( a->m->onkoUusi()) {
        jatka();
        return;
    }
    // Tuore data: jos tositetta muutettiin toisaalla vahvistuksen aikana, ei kirjoiteta päälle
    McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(a->m->id()), McpKutsu::Attribuutit(),
        [a, jatka](const QVariant& vastaus) {
            if( !TositeMuokkaus::samaSisalto(vastaus.toMap(), a->m->alkuperainen())) {
                a->op->virhe(QObject::tr("Tositetta %1 muutettiin toisaalla vahvistuksen aikana. Mitään ei tallennettu. "
                                         "Aja työkalu uudelleen kuivaharjoituksena.").arg(a->m->tunnus()));
                return;
            }
            jatka();
        },
        [a](const QString& virhe) {
            a->op->virhe(QObject::tr("Tositteen uudelleenluku ennen tallennusta epäonnistui: %1. Mitään ei tallennettu.").arg(virhe));
        });
}

/** Näyttää vahvistusdialogin (ei ohitettavissa) ja tallentaa vain hyväksyttäessä */
void vahvistaJaTallenna(OpPtr op, Ptr m, const McpVahvistus& vahvistus, const QString& tyokalu,
                        const QJsonObject& esikatselu, EnnenTallennusta ennen = EnnenTallennusta())
{
    if( !op->samaKirjanpito()) {
        op->virhe(vaihtui());
        return;
    }
    const qint64 jaljella = PALVELIMEN_AIKARAJA_MS - op->kello.elapsed();
    const qint64 varaus = m->lisattavatLiitteet().isEmpty() ? 25000 : 40000;
    const qint64 sekunnit = (jaljella - varaus) / 1000;
    if( sekunnit < 15) {
        op->virhe(QObject::tr("Työkalun aikaa ei jäänyt riittävästi käyttäjän vahvistukselle. Mitään ei tallennettu. "
                              "Kutsu työkalua uudelleen."));
        return;
    }
    const int aikaraja = static_cast<int>(std::min<qint64>(sekunnit, McpVahvistusDialogi::OLETUS_AIKARAJA_S));

    AjoPtr a = std::make_shared<Tallennusajo>();
    a->op = op;
    a->m = m;
    a->tyokalu = tyokalu;
    a->esikatselu = esikatselu;
    a->ennen = ennen;

    McpVahvistusDialogi::kysy(vahvistus, [a](bool hyvaksytty) {
        if( !hyvaksytty && !a->op->samaKirjanpito()) {
            a->op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui vahvistuksen aikana. Mitään ei tallennettu."));
            return;
        }
        if( !hyvaksytty) {
            qInfo() << "MCP: käyttäjä hylkäsi muutoksen" << a->tyokalu << a->op->kirjanpito;
            a->op->virhe(QObject::tr("Käyttäjä hylkäsi muutoksen Kitsaksessa (tai vahvistuksen aikaraja umpeutui). "
                                     "Mitään ei tallennettu. Älä yritä uudelleen kysymättä käyttäjältä."));
            return;
        }
        tarkistaJaTallenna(a);
    }, aikaraja);
}

/** Tositteen yhteenveto esikatseluun */
QJsonObject tositeJson(const Ptr& m, const QStringList& lisavaroitukset = QStringList())
{
    QJsonObject o;
    if( m->onkoUusi()) {
        o.insert("uusi", true);
    } else {
        o.insert("id", m->id());
        o.insert("tunnus", m->tunnus());
    }
    o.insert("tila", m->alkuperainenTila());
    o.insert("tila_nimi", Tosite::tilateksti(m->alkuperainenTila()));
    o.insert("tyyppi", m->tyyppi());
    o.insert("tyyppi_nimi", kp()->tositeTyypit()->nimi(m->tyyppi()));
    o.insert("pvm", m->pvm().toString(Qt::ISODate));
    o.insert("otsikko", m->otsikko());
    o.insert("debet_yhteensa", McpApu::sentitEuroiksi(m->debetSnt()));
    o.insert("kredit_yhteensa", McpApu::sentitEuroiksi(m->kreditSnt()));
    o.insert("muutokset", m->erotJson());
    QStringList varoitukset = lisavaroitukset;
    varoitukset << m->varoitukset();
    varoitukset.removeDuplicates();
    if( !varoitukset.isEmpty())
        o.insert("varoitukset", tekstiLista(varoitukset));
    return o;
}

// ---------------------------------------------------------------------------
// tosite_lisaa: syöte
// ---------------------------------------------------------------------------

struct VientiSyote
{
    int tili = 0;
    qlonglong debet = 0;
    qlonglong kredit = 0;
    bool onKohdennus = false;   int kohdennus = 0;
    bool onAlvkoodi = false;    int alvkoodi = 0;
    bool onAlvprosentti = false; double alvprosentti = 0.0;
    bool onSelite = false;      QString selite;
    bool onEra = false;         int era = 0;
    bool onKumppani = false;    int kumppani = 0;
    bool vastavienti = false;
};

bool lueVienti(const QJsonValue& arvo, VientiSyote& s, QString& virhe, const QString& kuka)
{
    if( !arvo.isObject()) {
        virhe = QObject::tr("%1: pitää olla olio.").arg(kuka);
        return false;
    }
    const QJsonObject o = arvo.toObject();
    if( !kokonaisluku(o.value("tili"), s.tili) || s.tili <= 0) {
        virhe = QObject::tr("%1: tili puuttuu tai on virheellinen.").arg(kuka);
        return false;
    }
    if( !kp()->tilit()->tili(s.tili)) {
        virhe = QObject::tr("%1: tiliä %2 ei ole tilikartassa.").arg(kuka).arg(s.tili);
        return false;
    }
    const bool onDebet = annettu(o, "debet");
    const bool onKredit = annettu(o, "kredit");
    if( (onDebet && !rahaa(o.value("debet"), s.debet)) || (onKredit && !rahaa(o.value("kredit"), s.kredit))) {
        virhe = QObject::tr("%1: debet/kredit pitää olla ei-negatiivinen euromäärä (esim. 123.45).").arg(kuka);
        return false;
    }
    if( (s.debet != 0) == (s.kredit != 0)) {
        virhe = QObject::tr("%1: anna joko debet tai kredit (nollasta poikkeava), ei molempia.").arg(kuka);
        return false;
    }
    if( annettu(o, "kohdennus")) {
        if( !kokonaisluku(o.value("kohdennus"), s.kohdennus) || s.kohdennus < 0) {
            virhe = QObject::tr("%1: kohdennus pitää olla kohdennuksen id.").arg(kuka);
            return false;
        }
        s.onKohdennus = true;
    }
    if( annettu(o, "alvkoodi")) {
        if( !kokonaisluku(o.value("alvkoodi"), s.alvkoodi) || s.alvkoodi < 0 || s.alvkoodi > 999) {
            virhe = QObject::tr("%1: alvkoodi on virheellinen.").arg(kuka);
            return false;
        }
        s.onAlvkoodi = true;
    }
    if( annettu(o, "alvprosentti")) {
        if( !desimaali(o.value("alvprosentti"), s.alvprosentti) || s.alvprosentti < 0.0 || s.alvprosentti > 100.0) {
            virhe = QObject::tr("%1: alvprosentti pitää olla 0–100.").arg(kuka);
            return false;
        }
        s.onAlvprosentti = true;
    }
    if( o.contains("selite") && !o.value("selite").isNull()) {
        if( !o.value("selite").isString()) {
            virhe = QObject::tr("%1: selite pitää olla teksti.").arg(kuka);
            return false;
        }
        s.selite = o.value("selite").toString().trimmed().left(1024);
        s.onSelite = true;
    }
    if( o.contains("era_id") && !o.value("era_id").isNull()) {
        if( !kokonaisluku(o.value("era_id"), s.era) || s.era < Kitsas::UUSI_ERA) {
            virhe = QObject::tr("%1: era_id pitää olla 0 (ei erää), -1 (uusi erä) tai erän avaavan viennin id.").arg(kuka);
            return false;
        }
        s.onEra = true;
    }
    if( annettu(o, "kumppani")) {
        if( !kokonaisluku(o.value("kumppani"), s.kumppani) || s.kumppani <= 0) {
            virhe = QObject::tr("%1: viennin kumppani pitää olla kumppanin id (luku).").arg(kuka);
            return false;
        }
        s.onKumppani = true;
    }
    s.vastavienti = totuus(o, "vastavienti", false);
    return true;
}

struct OteRiviSyote
{
    QDate pvm;
    qlonglong summa = 0;
    QString saajaMaksaja;
    QString viite;
    QString arkistotunnus;
    QString selite;
    QList<Osa> osat;      ///< tyhjä = Kitsaksen tiliotteen oletustili (asetukset)
};

struct LisaysSyote
{
    int tyyppi = 0;
    QDate pvm;
    QString otsikko;
    int tila = Tosite::KIRJANPIDOSSA;
    bool kuivaharjoitus = true;

    bool onKumppani = false;
    int kumppaniId = 0;
    QString kumppaniNimi;
    bool kumppaniUusi = false;

    bool onLasku = false;
    QString laskunumero;
    QDate laskupvm;
    QDate erapvm;
    QString viite;

    QList<VientiSyote> viennit;

    int pankkitili = 0;
    QString iban;
    QDate alkupvm;
    QDate loppupvm;
    QList<OteRiviSyote> rivit;

    QList<QByteArray> liiteSisallot;
    QList<TositeMuokkaus::LiiteTieto> liitteet;
};
using SyotePtr = std::shared_ptr<LisaysSyote>;

bool lueTyyppi(const QJsonValue& arvo, int& tyyppi)
{
    const QString s = arvo.toString().trimmed().toLower();
    if( s == "meno" || s == "100") tyyppi = TositeTyyppi::MENO;
    else if( s == "tulo" || s == "200") tyyppi = TositeTyyppi::TULO;
    else if( s == "siirto" || s == "300") tyyppi = TositeTyyppi::SIIRTO;
    else if( s == "tiliote" || s == "400") tyyppi = TositeTyyppi::TILIOTE;
    else if( s == "muistio" || s == "700") tyyppi = TositeTyyppi::MUISTIO;
    else if( arvo.isDouble()) {
        const int t = arvo.toInt();
        if( t == TositeTyyppi::MENO || t == TositeTyyppi::TULO || t == TositeTyyppi::SIIRTO
            || t == TositeTyyppi::TILIOTE || t == TositeTyyppi::MUISTIO)
            tyyppi = t;
        else
            return false;
    } else
        return false;
    return true;
}

/** Lukee ja tarkistaa liitetiedostot (sama tarkistus kuivaharjoituksessa ja tallennuksessa) */
bool lueLiitteet(const QJsonValue& arvo, LisaysSyote& s, QString& virhe)
{
    if( arvo.isUndefined() || arvo.isNull())
        return true;
    if( !arvo.isArray()) {
        virhe = QObject::tr("Parametri liitteet pitää olla lista [{polku}].");
        return false;
    }
    const QJsonArray taulu = arvo.toArray();
    if( taulu.size() > MAKS_LIITTEITA) {
        virhe = QObject::tr("Liitteitä voi lisätä enintään %1 kerralla.").arg(MAKS_LIITTEITA);
        return false;
    }
    qint64 yhteensa = 0;
    QSet<QString> polut;
    for(int i = 0; i < taulu.size(); i++) {
        const QJsonObject o = taulu.at(i).toObject();
        if( annettu(o, "liite_id")) {
            virhe = QObject::tr("liitteet[%1]: olemassa olevan liitteen (liite_id) kopiointia ei tueta; anna paikallisen tiedoston polku.").arg(i);
            return false;
        }
        if( !annettu(o, "polku") || !o.value("polku").isString()) {
            virhe = QObject::tr("liitteet[%1]: polku puuttuu.").arg(i);
            return false;
        }
        QByteArray sisalto;
        TositeMuokkaus::LiiteTieto tieto;
        QString lukuvirhe;
        if( !TositeMuokkaus::lueLiitetiedosto(o.value("polku").toString().trimmed(), sisalto, tieto, lukuvirhe)) {
            virhe = QObject::tr("liitteet[%1]: %2").arg(i).arg(lukuvirhe);
            return false;
        }
        if( polut.contains(tieto.polku)) {
            virhe = QObject::tr("liitteet[%1]: sama tiedosto on annettu useamman kerran.").arg(i);
            return false;
        }
        polut.insert(tieto.polku);
        yhteensa += tieto.koko;
        if( yhteensa > MAKS_LIITTEET_YHTEENSA) {
            virhe = QObject::tr("Liitteiden yhteiskoko ylittää 20 Mt.");
            return false;
        }
        s.liiteSisallot.append(sisalto);
        s.liitteet.append(tieto);
    }
    return true;
}

QJsonArray liitteetJson(const QList<TositeMuokkaus::LiiteTieto>& liitteet)
{
    QJsonArray lista;
    for(const auto& l : liitteet) {
        QJsonObject o;
        o.insert("nimi", l.nimi);
        o.insert("polku", QDir::toNativeSeparators(l.polku));
        o.insert("koko_tavua", static_cast<double>(l.koko));
        o.insert("tyyppi", l.tyyppi);
        o.insert("sha256_alku", l.tiiviste);
        lista.append(o);
    }
    return lista;
}

/** Ratkaisee tositteen kumppanin: id tai nimi -> olemassa oleva; uusi vain kumppani_uusi=true */
void ratkaiseKumppani(SyotePtr s, std::function<void(const QVariantMap& kumppani, bool uusi, const QString& virhe)> valmis)
{
    if( !s->onKumppani) {
        valmis(QVariantMap(), false, QString());
        return;
    }
    if( s->kumppaniId > 0) {
        const int id = s->kumppaniId;
        McpKutsu::hae(QStringLiteral("/kumppanit/%1").arg(id), McpKutsu::Attribuutit(),
            [id, valmis](const QVariant& vastaus) {
                const QVariantMap map = vastaus.toMap();
                if( map.value("id").toInt() != id) {
                    valmis(QVariantMap(), false, QObject::tr("Kumppania id %1 ei löydy.").arg(id));
                    return;
                }
                valmis(QVariantMap{{"id", id}, {"nimi", map.value("nimi").toString()}}, false, QString());
            },
            [valmis](const QString& virhe) {
                valmis(QVariantMap(), false, QObject::tr("Kumppanin haku epäonnistui: %1").arg(virhe));
            });
        return;
    }
    const QString nimi = s->kumppaniNimi;
    const bool uusiSallittu = s->kumppaniUusi;
    McpKutsu::hae(QStringLiteral("/kumppanit"), McpKutsu::Attribuutit(),
        [nimi, uusiSallittu, valmis](const QVariant& vastaus) {
            QList<QVariantMap> tasan;
            QStringList lahella;
            for(const auto& item : vastaus.toList()) {
                const QVariantMap map = item.toMap();
                const QString n = map.value("nimi").toString().trimmed();
                if( n.compare(nimi, Qt::CaseInsensitive) == 0)
                    tasan.append(map);
                else if( lahella.size() < 8 && (n.contains(nimi, Qt::CaseInsensitive) || nimi.contains(n, Qt::CaseInsensitive)) && n.length() > 2)
                    lahella << QStringLiteral("%1 (id %2)").arg(n).arg(map.value("id").toInt());
            }
            if( tasan.size() == 1) {
                valmis(QVariantMap{{"id", tasan.first().value("id").toInt()}, {"nimi", tasan.first().value("nimi").toString()}},
                       false, QString());
            } else if( tasan.size() > 1) {
                QStringList idt;
                for(const auto& t : tasan) idt << QString::number(t.value("id").toInt());
                valmis(QVariantMap(), false, QObject::tr("Nimellä \"%1\" löytyy useita kumppaneita (id %2). Anna kumppanin id.")
                                                 .arg(nimi, idt.join(", ")));
            } else if( uusiSallittu) {
                valmis(QVariantMap{{"nimi", nimi}}, true, QString());
            } else {
                valmis(QVariantMap(), false,
                       QObject::tr("Kumppania \"%1\" ei löydy.%2 Anna olemassa olevan kumppanin id tai nimi, tai salli uuden kumppanin "
                                   "luonti parametrilla kumppani_uusi=true (näytetään vahvistusikkunassa).")
                           .arg(nimi, lahella.isEmpty() ? QString() : QObject::tr(" Lähellä: %1.").arg(lahella.join(", "))));
            }
        },
        [valmis](const QString& virhe) {
            valmis(QVariantMap(), false, QObject::tr("Kumppanien haku epäonnistui: %1").arg(virhe));
        });
}

/** Vientien kumppanien nimet (GET /kumppanit/{id}) */
void haeVientiKumppanit(const QList<VientiSyote>& viennit,
                        std::function<void(const QMap<int, QString>&, const QString&)> valmis)
{
    QList<int> idt;
    for(const auto& s : viennit)
        if( s.onKumppani && !idt.contains(s.kumppani)) idt.append(s.kumppani);
    if( idt.isEmpty()) {
        valmis(QMap<int, QString>(), QString());
        return;
    }
    McpKokoaja* kokoaja = new McpKokoaja(static_cast<int>(idt.size()),
        [idt, valmis](const QList<QVariant>& tulokset) {
            QMap<int, QString> nimet;
            for(int i = 0; i < idt.size(); i++) {
                const QVariantMap map = tulokset.value(i).toMap();
                if( map.value("id").toInt() != idt.at(i)) {
                    valmis(QMap<int, QString>(), QObject::tr("Kumppania id %1 ei löydy.").arg(idt.at(i)));
                    return;
                }
                nimet.insert(idt.at(i), map.value("nimi").toString());
            }
            valmis(nimet, QString());
        },
        [valmis](const QString& virhe) {
            valmis(QMap<int, QString>(), QObject::tr("Kumppanin haku epäonnistui: %1").arg(virhe));
        });
    for(int i = 0; i < idt.size(); i++)
        McpKutsu::hae(QStringLiteral("/kumppanit/%1").arg(idt.at(i)), McpKutsu::Attribuutit(),
                      kokoaja->okIndeksille(i), kokoaja->virheFunktio());
}

/** Kaikkien syötteen erien id:t (> 0) */
QList<int> syotteenErat(const LisaysSyote& s)
{
    QList<int> idt;
    for(const auto& v : s.viennit)
        if( v.onEra && v.era > 0 && !idt.contains(v.era)) idt.append(v.era);
    for(const auto& r : s.rivit)
        for(const auto& o : r.osat)
            if( o.eraId > 0 && !idt.contains(o.eraId)) idt.append(o.eraId);
    return idt;
}

/**
 * Muodostaa meno-/tulo-/siirto-/muistiotositteen viennit. Meno ja tulo tyypitetään kuten
 * TuloMenoApuri (vastavienti ensimmäisenä OSTO/MYYNTI + VASTAKIRJAUS, rivit + KIRJAUS, ALV + ALVKIRJAUS),
 * jotta tosite avautuu Kitsaksen apurissa oikein; siirto kuten SiirtoApuri (kaksi vientiä, tyyppi SIIRTO).
 */
bool muodostaViennit(const LisaysSyote& s, const QVariantMap& kumppani, const QMap<int, QString>& vientiKumppanit,
                     QList<TositeVienti>& lista, int& vastaIndeksi, QStringList& varoitukset, QString& virhe)
{
    vastaIndeksi = -1;
    for(const auto& vs : s.viennit) {
        TositeVienti v;
        v.setPvm(s.pvm);
        v.setTili(vs.tili);
        if( vs.debet) v.setDebet(vs.debet);
        if( vs.kredit) v.setKredit(vs.kredit);
        if( vs.onKohdennus) v.setKohdennus(vs.kohdennus);
        if( vs.onAlvkoodi) v.setAlvKoodi(vs.alvkoodi);
        if( vs.onAlvprosentti) v.setAlvProsentti(vs.alvprosentti);
        if( vs.onSelite) v.setSelite(vs.selite);
        if( vs.onEra) v.setEra(vs.era);
        if( vs.onKumppani)
            v.setKumppani(QVariantMap{{"id", vs.kumppani}, {"nimi", vientiKumppanit.value(vs.kumppani)}});
        else if( !kumppani.isEmpty())
            v.setKumppani(kumppani);
        lista.append(v);
    }

    if( s.tyyppi == TositeTyyppi::MENO || s.tyyppi == TositeTyyppi::TULO) {
        const bool meno = s.tyyppi == TositeTyyppi::MENO;
        int merkityt = 0;
        for(int i = 0; i < s.viennit.size(); i++) {
            if( s.viennit.at(i).vastavienti) {
                vastaIndeksi = i;
                merkityt++;
            }
        }
        if( merkityt > 1) {
            virhe = QObject::tr("Vain yksi vienti voi olla vastavienti (maksutapa: pankki, kassa, ostovelka, myyntisaaminen …).");
            return false;
        }
        if( merkityt == 0) {
            QList<int> ehdokkaat;
            for(int i = 0; i < lista.size(); i++) {
                Tili* tili = kp()->tilit()->tili(lista.at(i).tili());
                if( tili && tili->onko(TiliLaji::TASE) && lista.at(i).alvKoodi() < AlvKoodi::ALVKIRJAUS
                    && !tili->onko(TiliLaji::ALVVELKA) && !tili->onko(TiliLaji::ALVSAATAVA))
                    ehdokkaat.append(i);
            }
            if( ehdokkaat.size() != 1) {
                virhe = QObject::tr("Merkitse %1tositteen vastavienti (maksutapa, esim. pankkitili tai %2) parametrilla vastavienti=true. "
                                    "Kitsaksen tulo-/menoapuri tarvitsee sen tunnistaakseen tositteen.")
                            .arg(meno ? QObject::tr("meno") : QObject::tr("tulo"), meno ? QObject::tr("ostovelat") : QObject::tr("myyntisaamiset"));
                return false;
            }
            vastaIndeksi = ehdokkaat.first();
        }
        const int pohja = meno ? TositeVienti::OSTO : TositeVienti::MYYNTI;
        TositeVienti vasta = lista.takeAt(vastaIndeksi);
        const VientiSyote vastaSyote = s.viennit.at(vastaIndeksi);
        vasta.setTyyppi(pohja + TositeVienti::VASTAKIRJAUS);
        Tili* vastatili = kp()->tilit()->tili(vasta.tili());
        if( vastatili && vastatili->eritellaankoTase() && !vastaSyote.onEra) {
            vasta.setEra(Kitsas::UUSI_ERA);     // kuten TuloMenoApuri: maksutapa "uusi erä" (lasku)
            varoitukset << QObject::tr("Vastaviennistä tilillä %1 muodostetaan uusi tase-erä.").arg(vasta.tili());
        }
        if( vasta.alvKoodi()) {
            virhe = QObject::tr("Vastaviennillä ei voi olla ALV-koodia.");
            return false;
        }
        lista.prepend(vasta);
        vastaIndeksi = 0;

        bool kirjauksia = false;
        for(int i = 1; i < lista.size(); i++) {
            TositeVienti& v = lista[i];
            const int koodi = v.alvKoodi();
            int tyyppi = pohja + TositeVienti::KIRJAUS;
            if( koodi == AlvKoodi::MAAHANTUONTI_VERO)
                tyyppi = pohja + TositeVienti::MAAHANTUONTIVASTAKIRJAUS;
            else if( koodi == AlvKoodi::VAHENNYSKELVOTON)
                tyyppi = pohja + TositeVienti::VAHENNYSKELVOTON;
            else if( koodi >= AlvKoodi::MAKSETTAVAALV) {
                virhe = QObject::tr("ALV-koodi %1 ei sovellu %2tositteelle; käytä muistiotositetta.").arg(koodi).arg(meno ? QObject::tr("meno") : QObject::tr("tulo"));
                return false;
            } else if( koodi >= AlvKoodi::ALVKIRJAUS)
                tyyppi = pohja + TositeVienti::ALVKIRJAUS;
            if( tyyppi != pohja + TositeVienti::KIRJAUS && !kirjauksia) {
                virhe = QObject::tr("ALV-vienti pitää antaa sen kirjausviennin jälkeen, johon se liittyy.");
                return false;
            }
            if( tyyppi == pohja + TositeVienti::KIRJAUS)
                kirjauksia = true;
            v.setTyyppi(tyyppi);
        }
        if( !kirjauksia) {
            virhe = QObject::tr("Tositteella pitää olla vastaviennin lisäksi vähintään yksi kirjausvienti.");
            return false;
        }
        // Nettokoodilliset rivit ilman ALV-vientiä: apuri lisäisi ALV-viennin muokattaessa
        for(int i = 1; i < lista.size(); i++) {
            const int koodi = lista.at(i).alvKoodi();
            const bool nettokoodi = koodi == AlvKoodi::OSTOT_NETTO || koodi == AlvKoodi::MYYNNIT_NETTO
                                    || koodi == AlvKoodi::MAKSUPERUSTEINEN_OSTO || koodi == AlvKoodi::MAKSUPERUSTEINEN_MYYNTI;
            if( lista.at(i).tyyppi() % 100 == TositeVienti::KIRJAUS && nettokoodi) {
                const bool seuraavaAlv = i + 1 < lista.size() && lista.at(i + 1).tyyppi() % 100 == TositeVienti::ALVKIRJAUS;
                if( !seuraavaAlv)
                    varoitukset << QObject::tr("Viennillä tilille %1 on nettokoodi %2 ilman seuraavaa ALV-vientiä. Kitsaksen apuri "
                                               "lisää ALV-viennin, jos tositetta muokataan; anna ALV-vienti tai käytä bruttokoodia.")
                                       .arg(lista.at(i).tili()).arg(koodi);
            }
        }
        if( s.onLasku && (s.laskupvm.isValid() || s.erapvm.isValid() || !s.viite.isEmpty())) {
            if( !vastatili || !(vastatili->onko(TiliLaji::OSTOVELKA) || vastatili->onko(TiliLaji::MYYNTISAATAVA))) {
                virhe = QObject::tr("Laskupäivä, eräpäivä ja viite tallennetaan vain, kun vastavienti on ostovelka- tai "
                                    "myyntisaamistilillä (kuten Kitsaksen apurissa).");
                return false;
            }
        }
    } else if( s.tyyppi == TositeTyyppi::SIIRTO) {
        if( lista.size() == 2) {
            for(auto& v : lista)
                v.setTyyppi(TositeVienti::SIIRTO);
        } else {
            varoitukset << QObject::tr("Kitsaksen siirtoapuri käsittelee kahden viennin siirtoja; tämä tosite avautuu tavallisena kirjauksena.");
        }
        for(const auto& vs : s.viennit)
            if( vs.vastavienti) {
                virhe = QObject::tr("vastavienti-merkintää käytetään vain meno- ja tulotositteilla.");
                return false;
            }
    } else {
        for(const auto& vs : s.viennit)
            if( vs.vastavienti) {
                virhe = QObject::tr("vastavienti-merkintää käytetään vain meno- ja tulotositteilla.");
                return false;
            }
    }
    return true;
}

// ---------------------------------------------------------------------------
// tosite_lisaa
// ---------------------------------------------------------------------------

class TositeLisaaTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tosite_lisaa"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Lisää kirjanpitoon uuden tositteen (muuttaa kirjanpitoa) ja halutessa liitteet paikallisista tiedostoista. TÄRKEÄÄ: "
            "kutsu AINA ensin kuivaharjoitus=true (oletus), joka ei tallenna mitään vaan palauttaa viennit, liitteet ja varoitukset. "
            "Näytä ne käyttäjälle ja kutsu vasta sitten uudelleen TÄSMÄLLEEN samoilla parametreilla kuivaharjoitus=false; Kitsas "
            "näyttää silloin vahvistusikkunan (vastattava noin 90 s kuluessa), jossa näkyvät myös liitetiedostojen nimet ja koot. "
            "tyyppi: meno | tulo | siirto | muistio | tiliote. viennit (ei tiliotteella): [{tili, debet|kredit (euroina, ei "
            "negatiivisia), selite?, kohdennus?, alvkoodi?, alvprosentti?, era_id? (0 = ei erää, -1 = uusi erä, muuten erän "
            "avaavan viennin id), kumppani? (id), vastavienti? (meno/tulo: maksutavan vienti, esim. pankki tai ostovelat)}]. "
            "Debetin ja kreditin pitää täsmätä. ALV-viennit annetaan omina vienteinään heti kirjausviennin jälkeen (ALV-koodi on "
            "merkintä). Meno-/tulotositteen viennit tyypitetään kuten Kitsaksen tulo-/menoapuri. kumppani: olemassa olevan "
            "kumppanin id tai nimi; uusi luodaan vain kumppani_uusi=true. lasku (meno/tulo): {numero, laskupvm, erapvm, viite}. "
            "tiliote (tyyppi=tiliote): {tili tai iban, alkupvm, loppupvm, rivit:[{pvm, summa (+ tilille / − tililtä), "
            "saaja_maksaja?, viite?, arkistotunnus?, selite?, ja kohdistus: era_id (avoin erä) TAI tili (+ alvkoodi, alvprosentti, "
            "kohdennus) TAI osat:[{summa, era_id|tili, …}]}]}; vastaviennit muodostetaan kuten Kitsaksen tilioteapurissa. "
            "liitteet: [{polku}] absoluuttinen paikallinen tiedostopolku (PDF, JPEG, PNG, XML, CSV, teksti; enintään 10 Mt/tiedosto). "
            "tila: kirjanpitoon (oletus) | luonnos. Lukitulle kaudelle ei voi kirjata. Palauttaa uuden tositteen id:n, tunnuksen "
            "ja liitteiden id:t; tallennus tarkistetaan lukemalla tosite takaisin.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "tyyppi": {"type": "string", "enum": ["meno", "tulo", "siirto", "muistio", "tiliote"], "description": "Tositelaji."},
                "pvm": {"type": "string", "description": "Tositteen päivä VVVV-KK-PP (tiliotteella oletus loppupvm)."},
                "otsikko": {"type": "string", "description": "Tositteen otsikko (tiliotteella oletus 'Tiliote pp.kk.vvvv - pp.kk.vvvv tilin nimi')."},
                "kumppani": {"type": ["integer", "string"], "description": "Olemassa olevan kumppanin id tai nimi."},
                "kumppani_uusi": {"type": "boolean", "default": false, "description": "true = luo uusi kumppani, jos nimellä ei löydy (näytetään vahvistuksessa)."},
                "lasku": {
                    "type": "object",
                    "description": "Meno-/tulotositteen laskutiedot.",
                    "properties": {
                        "numero": {"type": "string"},
                        "laskupvm": {"type": "string"},
                        "erapvm": {"type": "string"},
                        "viite": {"type": "string"}
                    }
                },
                "viennit": {
                    "type": "array",
                    "description": "Viennit (ei tiliotteella).",
                    "items": {
                        "type": "object",
                        "properties": {
                            "tili": {"type": "integer"},
                            "debet": {"type": ["number", "string"]},
                            "kredit": {"type": ["number", "string"]},
                            "selite": {"type": "string", "description": "Oletus: otsikko."},
                            "kohdennus": {"type": "integer"},
                            "alvkoodi": {"type": "integer"},
                            "alvprosentti": {"type": ["number", "string"]},
                            "era_id": {"type": "integer", "description": "0 = ei erää, -1 = uusi erä, muuten erän avaavan viennin id."},
                            "kumppani": {"type": "integer", "description": "Kumppanin id (oletus: tositteen kumppani)."},
                            "vastavienti": {"type": "boolean", "description": "Meno/tulo: tämä on maksutavan vastavienti."}
                        },
                        "required": ["tili"]
                    }
                },
                "tiliote": {
                    "type": "object",
                    "description": "Tiliotteen tiedot, kun tyyppi=tiliote.",
                    "properties": {
                        "tili": {"type": "integer", "description": "Pankkitilin numero."},
                        "iban": {"type": "string"},
                        "alkupvm": {"type": "string"},
                        "loppupvm": {"type": "string"},
                        "rivit": {
                            "type": "array",
                            "items": {
                                "type": "object",
                                "properties": {
                                    "pvm": {"type": "string"},
                                    "summa": {"type": ["number", "string"], "description": "Euroina: + tilille, − tililtä."},
                                    "saaja_maksaja": {"type": "string"},
                                    "viite": {"type": "string"},
                                    "arkistotunnus": {"type": "string"},
                                    "selite": {"type": "string"},
                                    "era_id": {"type": "integer", "description": "Avoimen erän id (esim. ostolaskun maksu)."},
                                    "tili": {"type": "integer", "description": "Vastatili (tulo/meno/tase)."},
                                    "alvkoodi": {"type": "integer"},
                                    "alvprosentti": {"type": ["number", "string"]},
                                    "kohdennus": {"type": "integer"},
                                    "osat": {"type": "array", "items": {"type": "object"}, "description": "Jaettu rivi: [{summa, era_id|tili, alvkoodi?, alvprosentti?, kohdennus?, selite?}], summat yhteensä = |summa|."}
                                },
                                "required": ["pvm", "summa"]
                            }
                        }
                    }
                },
                "liitteet": {
                    "type": "array",
                    "items": {"type": "object", "properties": {"polku": {"type": "string", "description": "Absoluuttinen paikallinen tiedostopolku."}}},
                    "description": "Liitetiedostot (enintään 10, kukin enintään 10 Mt)."
                },
                "tila": {"type": "string", "enum": ["kirjanpitoon", "luonnos"], "default": "kirjanpitoon"},
                "kuivaharjoitus": {"type": "boolean", "default": true, "description": "true = vain esikatselu, mitään ei tallenneta. false = tallenna (käyttäjän vahvistuksen jälkeen)."}
            },
            "required": ["tyyppi"]
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_MUOKKAUS; }
    bool kirjoittaa() const override { return true; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        OpPtr op = aloitaOperaatio(valmisFunktio);
        if( !op) return;

        SyotePtr s = std::make_shared<LisaysSyote>();
        QString virhe;
        if( !lueSyote(parametrit, *s, virhe)) {
            op->virhe(virhe);
            return;
        }

        // 1. Kumppanit
        ratkaiseKumppani(s, [op, s](const QVariantMap& kumppani, bool uusiKumppani, const QString& virhe) {
            if( !virhe.isEmpty()) { op->virhe(virhe); return; }
            haeVientiKumppanit(s->viennit, [op, s, kumppani, uusiKumppani](const QMap<int, QString>& nimet, const QString& virhe) {
                if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                // 2. Erät
                haeErat(syotteenErat(*s), [op, s, kumppani, uusiKumppani, nimet]
                        (const QMap<int, EraTieto>& erat, const QStringList& eraEsteet, const QString& virhe) {
                    if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                    if( !op->samaKirjanpito()) { op->virhe(vaihtui()); return; }
                    rakenna(op, s, kumppani, uusiKumppani, nimet, erat, eraEsteet);
                });
            });
        });
    }

private:
    static bool lueSyote(const QJsonObject& p, LisaysSyote& s, QString& virhe)
    {
        if( !lueTyyppi(p.value("tyyppi"), s.tyyppi)) {
            virhe = QObject::tr("Parametri tyyppi puuttuu tai on virheellinen (meno, tulo, siirto, muistio tai tiliote).");
            return false;
        }
        const bool tiliote = s.tyyppi == TositeTyyppi::TILIOTE;
        if( annettu(p, "pvm")) {
            s.pvm = isoPvm(p.value("pvm"));
            if( !s.pvm.isValid()) {
                virhe = QObject::tr("Parametri pvm pitää olla muodossa VVVV-KK-PP.");
                return false;
            }
        } else if( !tiliote) {
            virhe = QObject::tr("Parametri pvm puuttuu (VVVV-KK-PP).");
            return false;
        }
        s.otsikko = p.value("otsikko").toString().trimmed().left(512);
        if( s.otsikko.isEmpty() && !tiliote) {
            virhe = QObject::tr("Parametri otsikko puuttuu.");
            return false;
        }

        const QString tila = p.value("tila").toString().trimmed().toLower();
        if( tila.isEmpty() || tila == "kirjanpitoon" || tila == "kirjanpidossa")
            s.tila = Tosite::KIRJANPIDOSSA;
        else if( tila == "luonnos")
            s.tila = Tosite::LUONNOS;
        else {
            virhe = QObject::tr("Parametri tila pitää olla kirjanpitoon tai luonnos.");
            return false;
        }
        s.kuivaharjoitus = totuus(p, "kuivaharjoitus", true);

        // Kumppani
        if( annettu(p, "kumppani")) {
            if( tiliote) {
                virhe = QObject::tr("Tiliotteella ei anneta tositteen kumppania; anna saaja_maksaja riveittäin.");
                return false;
            }
            const QJsonValue k = p.value("kumppani");
            int id = 0;
            if( k.isDouble() || (k.isString() && QRegularExpression(QStringLiteral("^\\s*\\d+\\s*$")).match(k.toString()).hasMatch())) {
                if( !kokonaisluku(k, id) || id <= 0) {
                    virhe = QObject::tr("Parametri kumppani on virheellinen.");
                    return false;
                }
                s.kumppaniId = id;
            } else if( k.isString()) {
                s.kumppaniNimi = k.toString().trimmed().left(256);
            } else {
                virhe = QObject::tr("Parametri kumppani pitää olla kumppanin id tai nimi.");
                return false;
            }
            s.onKumppani = true;
            s.kumppaniUusi = totuus(p, "kumppani_uusi", false);
        }

        // Lasku
        if( p.value("lasku").isObject()) {
            if( s.tyyppi != TositeTyyppi::MENO && s.tyyppi != TositeTyyppi::TULO) {
                virhe = QObject::tr("Laskutiedot annetaan vain meno- ja tulotositteille.");
                return false;
            }
            const QJsonObject l = p.value("lasku").toObject();
            s.onLasku = true;
            s.laskunumero = l.value("numero").toVariant().toString().trimmed().left(64);
            if( annettu(l, "laskupvm")) {
                s.laskupvm = isoPvm(l.value("laskupvm"));
                if( !s.laskupvm.isValid()) { virhe = QObject::tr("lasku.laskupvm on virheellinen (VVVV-KK-PP)."); return false; }
            }
            if( annettu(l, "erapvm")) {
                s.erapvm = isoPvm(l.value("erapvm"));
                if( !s.erapvm.isValid()) { virhe = QObject::tr("lasku.erapvm on virheellinen (VVVV-KK-PP)."); return false; }
            }
            s.viite = l.value("viite").toVariant().toString().remove(' ').trimmed().left(64);
        } else if( annettu(p, "lasku")) {
            virhe = QObject::tr("Parametri lasku pitää olla olio {numero, laskupvm, erapvm, viite}.");
            return false;
        }

        // Viennit tai tiliote
        if( tiliote) {
            if( annettu(p, "viennit")) {
                virhe = QObject::tr("Tiliotteelle ei anneta vientejä; anna tiliote.rivit, joista viennit muodostetaan kuten Kitsaksen tilioteapurissa.");
                return false;
            }
            if( !lueTiliote(p.value("tiliote"), s, virhe))
                return false;
        } else {
            if( annettu(p, "tiliote")) {
                virhe = QObject::tr("Parametri tiliote annetaan vain, kun tyyppi=tiliote.");
                return false;
            }
            if( !p.value("viennit").isArray()) {
                virhe = QObject::tr("Parametri viennit puuttuu tai ei ole lista.");
                return false;
            }
            const QJsonArray taulu = p.value("viennit").toArray();
            if( taulu.size() < 2 || taulu.size() > MAKS_VIENTEJA) {
                virhe = QObject::tr("Vientejä pitää olla 2–%1.").arg(MAKS_VIENTEJA);
                return false;
            }
            for(int i = 0; i < taulu.size(); i++) {
                VientiSyote v;
                if( !lueVienti(taulu.at(i), v, virhe, QObject::tr("viennit[%1]").arg(i)))
                    return false;
                s.viennit.append(v);
            }
        }

        const QDate paatetty = kp()->tilitpaatetty();
        if( paatetty.isValid() && s.pvm.isValid() && s.pvm <= paatetty) {
            virhe = QObject::tr("Päivä %1 on lukitulla kaudella (tilit päätetty %2). Lukitulle kaudelle ei voi kirjata.")
                        .arg(s.pvm.toString(Qt::ISODate), paatetty.toString(Qt::ISODate));
            return false;
        }

        return lueLiitteet(p.value("liitteet"), s, virhe);
    }

    static bool lueTiliote(const QJsonValue& arvo, LisaysSyote& s, QString& virhe)
    {
        if( !arvo.isObject()) {
            virhe = QObject::tr("Parametri tiliote puuttuu: {tili tai iban, alkupvm, loppupvm, rivit}.");
            return false;
        }
        const QJsonObject t = arvo.toObject();
        if( annettu(t, "tili")) {
            if( !kokonaisluku(t.value("tili"), s.pankkitili) || !kp()->tilit()->tili(s.pankkitili)) {
                virhe = QObject::tr("tiliote.tili on virheellinen tai sitä ei ole tilikartassa.");
                return false;
            }
        }
        if( annettu(t, "iban")) {
            s.iban = t.value("iban").toString().remove(' ').trimmed().toUpper();
            const Tili ibanTili = kp()->tilit()->tiliIbanilla(s.iban);
            if( !ibanTili.numero()) {
                virhe = QObject::tr("IBAN-tiliä %1 ei löydy tilikartasta.").arg(s.iban);
                return false;
            }
            if( s.pankkitili && s.pankkitili != ibanTili.numero()) {
                virhe = QObject::tr("tiliote.tili %1 ja IBAN-tili %2 eivät täsmää.").arg(s.pankkitili).arg(ibanTili.numero());
                return false;
            }
            s.pankkitili = ibanTili.numero();
        }
        if( !s.pankkitili) {
            virhe = QObject::tr("Anna tiliote.tili tai tiliote.iban.");
            return false;
        }
        Tili* pankki = kp()->tilit()->tili(s.pankkitili);
        if( !pankki || !pankki->onko(TiliLaji::RAHAVARAT)) {
            virhe = QObject::tr("Tili %1 ei ole rahavaratili (pankkitili).").arg(s.pankkitili);
            return false;
        }
        s.alkupvm = isoPvm(t.value("alkupvm"));
        s.loppupvm = isoPvm(t.value("loppupvm"));
        if( !s.alkupvm.isValid() || !s.loppupvm.isValid() || s.alkupvm > s.loppupvm) {
            virhe = QObject::tr("tiliote.alkupvm ja tiliote.loppupvm pitää antaa (VVVV-KK-PP), alku <= loppu.");
            return false;
        }
        if( s.pvm.isValid() && s.pvm != s.loppupvm) {
            virhe = QObject::tr("Tiliotteen päivä on sen loppupäivä (kuten Kitsaksen tilioteapurissa); jätä pvm pois tai anna %1.")
                        .arg(s.loppupvm.toString(Qt::ISODate));
            return false;
        }
        s.pvm = s.loppupvm;
        if( s.otsikko.isEmpty())
            s.otsikko = QObject::tr("Tiliote %1 - %2 %3").arg(pvmTeksti(s.alkupvm), pvmTeksti(s.loppupvm), pankki->nimi());

        if( !t.value("rivit").isArray()) {
            virhe = QObject::tr("tiliote.rivit puuttuu tai ei ole lista.");
            return false;
        }
        const QJsonArray taulu = t.value("rivit").toArray();
        if( taulu.isEmpty() || taulu.size() > MAKS_TILIOTERIVEJA) {
            virhe = QObject::tr("Tiliotteella pitää olla 1–%1 riviä.").arg(MAKS_TILIOTERIVEJA);
            return false;
        }
        for(int i = 0; i < taulu.size(); i++) {
            const QString kuka = QObject::tr("tiliote.rivit[%1]").arg(i);
            if( !taulu.at(i).isObject()) {
                virhe = QObject::tr("%1: pitää olla olio.").arg(kuka);
                return false;
            }
            const QJsonObject o = taulu.at(i).toObject();
            OteRiviSyote r;
            r.pvm = isoPvm(o.value("pvm"));
            if( !r.pvm.isValid()) {
                virhe = QObject::tr("%1: pvm puuttuu tai on virheellinen.").arg(kuka);
                return false;
            }
            if( !etumerkillinen(o.value("summa"), r.summa) || r.summa == 0) {
                virhe = QObject::tr("%1: summa puuttuu tai on 0 (euroina, + tilille / − tililtä).").arg(kuka);
                return false;
            }
            r.saajaMaksaja = o.value("saaja_maksaja").toString().trimmed().left(256);
            r.viite = o.value("viite").toVariant().toString().remove(' ').trimmed().left(64);
            r.arkistotunnus = o.value("arkistotunnus").toString().trimmed().left(64);
            r.selite = o.value("selite").toString().trimmed().left(1024);
            if( onKohdistusta(o)) {
                if( !lueKohdistus(o, r.osat, virhe, kuka))
                    return false;
            }
            s.rivit.append(r);
        }
        return true;
    }

    static void rakenna(OpPtr op, SyotePtr s, const QVariantMap& kumppani, bool uusiKumppani,
                        const QMap<int, QString>& vientiKumppanit, const QMap<int, EraTieto>& erat,
                        const QStringList& eraEsteet)
    {
        const bool tiliote = s->tyyppi == TositeTyyppi::TILIOTE;
        if( tiliote && !eraEsteet.isEmpty()) {
            op->virhe(QObject::tr("Tiliotetta ei voi luoda näin. Mitään ei tallennettu:\n- %1").arg(eraEsteet.join(QStringLiteral("\n- "))));
            return;
        }

        Ptr m = TositeMuokkaus::uusi(s->tyyppi, s->pvm, s->otsikko);
        m->asetaUudenTila(s->tila);
        QStringList varoitukset;
        QString virhe;
        QList<TositeVienti> lista;
        QJsonArray riviYhteenveto;

        if( tiliote) {
            // Kuten TilioteApuri::teeTositteelle: tiliotetiedot, ei tositteen kumppania
            QVariantMap tiliotetieto;
            tiliotetieto.insert("alkupvm", s->alkupvm.toString(Qt::ISODate));
            tiliotetieto.insert("loppupvm", s->loppupvm.toString(Qt::ISODate));
            tiliotetieto.insert("tili", s->pankkitili);
            m->tosite()->setData(Tosite::TILIOTE, tiliotetieto);

            QStringList uudetKumppanit;
            for(int i = 0; i < s->rivit.size(); i++) {
                const OteRiviSyote& r = s->rivit.at(i);
                const QString kuka = QObject::tr("Rivi %1").arg(i + 1);
                TositeVienti pankki;
                pankki.setPvm(r.pvm);
                pankki.setTili(s->pankkitili);
                pankki.setSelite(r.selite);
                pankki.setDebet(Euro::fromCents(r.summa));      // negatiivinen -> kredit (TositeVienti::setDebet)
                if( !r.saajaMaksaja.isEmpty()) {
                    pankki.setKumppani(QVariantMap{{"nimi", r.saajaMaksaja}});
                    if( !uudetKumppanit.contains(r.saajaMaksaja)) uudetKumppanit << r.saajaMaksaja;
                }
                pankki.setArkistotunnus(r.arkistotunnus.length() > 10 ? r.arkistotunnus : pseudoarkistotunnus(i + 1));
                if( !r.viite.isEmpty()) pankki.setViite(r.viite);

                QList<Osa> osat = r.osat;
                if( osat.isEmpty()) {
                    // Kuten tiliotteen tuonti (TilioteKirjausRivi): asetusten oletustulo-/menotili
                    int oletus = 0;
                    if( r.summa > 0 && kp()->asetukset()->onko("TilioteTuloKaytossa"))
                        oletus = kp()->asetukset()->luku("TilioteTulotili");
                    else if( r.summa < 0 && kp()->asetukset()->onko("TilioteMenoKaytossa"))
                        oletus = kp()->asetukset()->luku("TilioteMenotili");
                    if( !oletus || !kp()->tilit()->tili(oletus)) {
                        op->virhe(QObject::tr("%1: kohdistus puuttuu (era_id, tili tai osat), eikä Kitsakseen ole määritetty "
                                              "tiliotteen oletustiliä.").arg(kuka));
                        return;
                    }
                    Osa o;
                    o.tili = oletus;
                    osat.append(o);
                    varoitukset << QObject::tr("%1 kirjataan tiliotteen oletustilille %2.").arg(kuka, tiliTeksti(oletus));
                }
                RivinKohdistus k;
                if( !laskeVastaviennit(pankki, osat, erat, k, virhe, kuka)) {
                    op->virhe(virhe);
                    return;
                }
                pankki.setTyyppi(k.rivityyppi + TositeVienti::VASTAKIRJAUS);
                lista.append(pankki);
                lista.append(k.viennit);
                varoitukset << k.varoitukset;
                if( r.pvm < s->alkupvm || r.pvm > s->loppupvm)
                    varoitukset << QObject::tr("%1: päivä %2 on tiliotteen jakson ulkopuolella.").arg(kuka, pvmTeksti(r.pvm));

                QJsonObject ro;
                ro.insert("rivi", i + 1);
                ro.insert("pvm", r.pvm.toString(Qt::ISODate));
                ro.insert("summa", McpApu::sentitEuroiksi(r.summa));
                ro.insert("rivityyppi", rivityyppiTeksti(k.rivityyppi));
                QJsonArray vastat;
                for(const auto& v : k.viennit)
                    vastat.append(TositeMuokkaus::vientiJson(v));
                ro.insert("vastaviennit", vastat);
                riviYhteenveto.append(ro);
            }
            if( !uudetKumppanit.isEmpty())
                varoitukset << QObject::tr("Saajat/maksajat tallennetaan pankkivienneille nimellä; Kitsas yhdistää ne olemassa oleviin "
                                           "kumppaneihin tai lisää uusina kuten tiliotteen tuonnissa (%1).").arg(uudetKumppanit.join(", "));
        } else {
            int vastaIndeksi = -1;
            if( !muodostaViennit(*s, kumppani, vientiKumppanit, lista, vastaIndeksi, varoitukset, virhe)) {
                op->virhe(virhe);
                return;
            }
            if( (s->tyyppi == TositeTyyppi::MENO || s->tyyppi == TositeTyyppi::TULO) && !kumppani.isEmpty())
                m->tosite()->asetaKumppani(kumppani);
            if( s->onLasku) {
                if( !s->laskunumero.isEmpty()) m->tosite()->asetaLaskuNumero(s->laskunumero);
                if( s->laskupvm.isValid()) m->tosite()->asetaLaskupvm(s->laskupvm);
                if( s->erapvm.isValid()) m->tosite()->asetaErapvm(s->erapvm);
                if( !s->viite.isEmpty()) m->tosite()->asetaViite(s->viite);
            }
        }

        // Käteissarja kuten kirjausnäkymässä
        for(const auto& v : lista) {
            Tili* tili = kp()->tilit()->tili(v.tili());
            if( tili && tili->onko(TiliLaji::KATEINEN)) {
                m->tosite()->asetaSarja(kp()->tositeTyypit()->sarja(s->tyyppi, true));
                break;
            }
        }
        m->asetaViennit(lista);

        if( uusiKumppani)
            varoitukset << QObject::tr("Kitsakseen luodaan UUSI kumppani \"%1\".").arg(kumppani.value("nimi").toString());

        // Erien saldot (tiliotteella erän pitää olla avoin, muuten varoitus)
        QStringList esteet;
        const QJsonArray eraLista = tarkistaEraSaldot(erat, QMap<int, qlonglong>(), lista, tiliote, esteet, varoitukset);

        QList<TositeMuokkaus::EraMuutos> eraMuutokset;
        lisaaEraMuutokset(lista, eraMuutokset);

        TositeMuokkaus::tarkistaErat(eraMuutokset, QSet<int>(),
            [op, s, m, esteet, varoitukset, eraLista, riviYhteenveto, kumppani, uusiKumppani]
            (const QStringList& eraEsteet, const QString& virhe) {
                if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                if( !op->samaKirjanpito()) { op->virhe(vaihtui()); return; }
                QStringList kaikkiEsteet = esteet;
                kaikkiEsteet << eraEsteet << m->esteet();
                kaikkiEsteet.removeDuplicates();
                if( !kaikkiEsteet.isEmpty()) {
                    op->virhe(QObject::tr("Tositetta ei voi lisätä näin. Mitään ei tallennettu:\n- %1")
                                  .arg(kaikkiEsteet.join(QStringLiteral("\n- "))));
                    return;
                }
                QJsonObject tulos;
                tulos.insert("tosite", tositeJson(m, varoitukset));
                if( !kumppani.isEmpty()) {
                    QJsonObject ko;
                    if( kumppani.value("id").toInt()) ko.insert("id", kumppani.value("id").toInt());
                    ko.insert("nimi", kumppani.value("nimi").toString());
                    ko.insert("uusi", uusiKumppani);
                    tulos.insert("kumppani", ko);
                }
                if( !riviYhteenveto.isEmpty()) tulos.insert("tiliotteen_rivit", riviYhteenveto);
                if( !eraLista.isEmpty()) tulos.insert("erat", eraLista);
                if( !s->liitteet.isEmpty()) tulos.insert("liitteet", liitteetJson(s->liitteet));

                if( s->kuivaharjoitus) {
                    tulos.insert("kuivaharjoitus", true);
                    tulos.insert("tallennettu", false);
                    tulos.insert("ohje", kuivaharjoitusOhje(QStringLiteral("tosite_lisaa")));
                    op->lopeta(McpTulos::ok(tulos));
                    return;
                }

                const QString laji = kp()->tositeTyypit()->nimi(s->tyyppi);
                McpVahvistus v = perusVahvistus(
                    QObject::tr("Vahvista tositteen lisäys (MCP)"),
                    QObject::tr("<b>Tekoälyavustaja pyytää lisäämään kirjanpitoon uuden tositteen (%1).</b><br>"
                                "Tarkista viennit%2 huolellisesti ennen hyväksymistä.")
                        .arg(laji.toHtmlEscaped(), s->liitteet.isEmpty() ? QString() : QObject::tr(" ja liitetiedostot")),
                    QObject::tr("Lisää tosite"));
                v.tiedot.append(qMakePair(QObject::tr("Tositelaji"), laji));
                v.tiedot.append(qMakePair(QObject::tr("Päivä"), pvmTeksti(m->pvm())));
                v.tiedot.append(qMakePair(QObject::tr("Otsikko"), m->otsikko()));
                v.tiedot.append(qMakePair(QObject::tr("Tila"), Tosite::tilateksti(s->tila)));
                if( !kumppani.isEmpty())
                    v.tiedot.append(qMakePair(QObject::tr("Kumppani"), uusiKumppani
                                                  ? QObject::tr("%1 (UUSI – luodaan)").arg(kumppani.value("nimi").toString())
                                                  : QObject::tr("%1 (id %2)").arg(kumppani.value("nimi").toString()).arg(kumppani.value("id").toInt())));
                if( s->onLasku) {
                    QStringList lasku;
                    if( !s->laskunumero.isEmpty()) lasku << QObject::tr("nro %1").arg(s->laskunumero);
                    if( s->laskupvm.isValid()) lasku << QObject::tr("laskupvm %1").arg(pvmTeksti(s->laskupvm));
                    if( s->erapvm.isValid()) lasku << QObject::tr("eräpvm %1").arg(pvmTeksti(s->erapvm));
                    if( !s->viite.isEmpty()) lasku << QObject::tr("viite %1").arg(s->viite);
                    v.tiedot.append(qMakePair(QObject::tr("Lasku"), lasku.join(", ")));
                }
                if( s->tyyppi == TositeTyyppi::TILIOTE)
                    v.tiedot.append(qMakePair(QObject::tr("Tiliote"), QObject::tr("%1, %2 – %3, %4 riviä")
                                                  .arg(tiliTeksti(s->pankkitili), pvmTeksti(s->alkupvm), pvmTeksti(s->loppupvm))
                                                  .arg(s->rivit.size())));
                for(int i = 0; i < s->liitteet.size(); i++) {
                    const auto& l = s->liitteet.at(i);
                    v.tiedot.append(qMakePair(QObject::tr("Liite %1").arg(i + 1),
                                              QObject::tr("%1 – %2 (%L3 tavua, %4) – %5")
                                                  .arg(l.nimi, kokoTeksti(l.koko)).arg(l.koko).arg(l.tyyppi, QDir::toNativeSeparators(l.polku))));
                }
                m->lisaaVahvistukseen(v);
                QStringList kaikkiVaroitukset = varoitukset;
                kaikkiVaroitukset << m->varoitukset();
                if( !s->liitteet.isEmpty())
                    kaikkiVaroitukset << QObject::tr("Liitetiedostot tallennetaan kirjanpitoon (%1) Kitsaksen omalla liitetoiminnolla; "
                                                     "yli 100 kt:n kuvat Kitsas pienentää JPEG-muotoon kuten käyttöliittymässä.")
                                             .arg(tallennusTeksti());
                kaikkiVaroitukset.removeDuplicates();
                v.varoitukset = kaikkiVaroitukset;
                v.lisatieto = summaTeksti(m).toHtmlEscaped();

                // Liitteet lisätään Tositteelle vasta hyväksynnän jälkeen, juuri ennen tallennusta
                EnnenTallennusta ennen = [s, m](QString& virhe) {
                    for(int i = 0; i < s->liitteet.size(); i++)
                        if( !m->lisaaLiite(s->liiteSisallot.at(i), s->liitteet.at(i), virhe))
                            return false;
                    return true;
                };
                vahvistaJaTallenna(op, m, v, QStringLiteral("tosite_lisaa"), tulos, ennen);
            });
    }
};

// ---------------------------------------------------------------------------
// tiliote_kohdista
// ---------------------------------------------------------------------------

struct KohdistusSyote
{
    int rivi = 0;
    int pankkiId = 0;
    bool onRivinSumma = false;
    qlonglong rivinSumma = 0;
    QList<Osa> osat;
};

class TilioteKohdistaTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tiliote_kohdista"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Kohdistaa tiliotetositteen rivejä (muuttaa kirjanpitoa): rivin vastavienti avoimeen erään (esim. ostolaskun tai "
            "myyntilaskun maksu) tai tilille (tulo, meno, siirto; ALV ja kohdennus). TÄRKEÄÄ: kutsu AINA ensin "
            "kuivaharjoitus=true (oletus), joka ei tallenna mitään vaan palauttaa rivit ennen/jälkeen, erien saldot ja "
            "varoitukset. Näytä ne käyttäjälle ja kutsu vasta sitten uudelleen TÄSMÄLLEEN samoilla parametreilla "
            "kuivaharjoitus=false; Kitsas näyttää yhden yhteisen vahvistusikkunan (vastattava noin 90 s kuluessa). "
            "Hae rivit ja kohdistusehdotukset ensin työkalulla tiliote. kohdistukset: [{pankkivienti_id (suositus) tai rivi "
            "(järjestysnumero 1..n tositteen vientijärjestyksessä), rivin_summa? (tarkistus, euroina etumerkillä), ja joko "
            "era_id (avoin erä: vastavienti erän tilille, erä ja kumppani erältä) TAI tili (+ alvkoodi, alvprosentti, "
            "kohdennus, selite, era_id 0/-1) TAI osat:[{summa, era_id|tili, …}] (jaettu rivi; summat yhteensä rivin summa, "
            "etumerkki kuten tiliote-työkalun vastaviennin summa)}]. Vain vastaviennit muuttuvat: pankkiviennin summa, päivä, tili ja tiedot "
            "säilyvät (vain sen rivityyppi päivitetään kuten Kitsaksen tilioteapurissa). Vastaviennit (myös ALV-viennit ja "
            "maksuperusteisen ALV:n tilitys) muodostetaan Kitsaksen tilioteapurin omalla logiikalla. Lukitun kauden tositteeseen ei "
            "voi koskea. Alkuperäinen tosite varmuuskopioidaan ja tallennus tarkistetaan lukemalla takaisin.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "tosite_id": {"type": "integer", "description": "Tiliotetositteen id."},
                "kohdistukset": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {
                            "pankkivienti_id": {"type": "integer", "description": "Rivin pankkiviennin id (ensisijainen tunniste)."},
                            "rivi": {"type": "integer", "description": "Rivin järjestysnumero 1..n."},
                            "rivin_summa": {"type": ["number", "string"], "description": "Valinnainen tarkistus: rivin summa euroina (+ tilille, − tililtä)."},
                            "era_id": {"type": "integer", "description": "Avoimen erän id (erän avaavan viennin id)."},
                            "tili": {"type": "integer", "description": "Vastatili, kun ei kohdisteta erään."},
                            "alvkoodi": {"type": "integer", "description": "Perusverokoodi, esim. 21 osto netto, 11 myynti netto, 0 ei alv. Oletus tilin ALV."},
                            "alvprosentti": {"type": ["number", "string"]},
                            "kohdennus": {"type": "integer"},
                            "selite": {"type": "string", "description": "Vastaviennin selite (oletus: erän tai rivin selite)."},
                            "osat": {
                                "type": "array",
                                "description": "Jaettu rivi: osien summat yhteensä rivin summa (joko rivin etumerkillä kuten tiliote-työkalun vastaviennit, tai kaikki itseisarvoina).",
                                "items": {
                                    "type": "object",
                                    "properties": {
                                        "summa": {"type": ["number", "string"]},
                                        "era_id": {"type": "integer"},
                                        "tili": {"type": "integer"},
                                        "alvkoodi": {"type": "integer"},
                                        "alvprosentti": {"type": ["number", "string"]},
                                        "kohdennus": {"type": "integer"},
                                        "selite": {"type": "string"}
                                    },
                                    "required": ["summa"]
                                }
                            }
                        }
                    }
                },
                "kuivaharjoitus": {"type": "boolean", "default": true, "description": "true = vain esikatselu, mitään ei tallenneta. false = tallenna (käyttäjän vahvistuksen jälkeen)."}
            },
            "required": ["tosite_id", "kohdistukset"]
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_MUOKKAUS; }
    bool kirjoittaa() const override { return true; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        OpPtr op = aloitaOperaatio(valmisFunktio);
        if( !op) return;

        int tositeId = 0;
        if( !kokonaisluku(parametrit.value("tosite_id"), tositeId) || tositeId <= 0) {
            op->virhe(QObject::tr("Parametri tosite_id puuttuu tai on virheellinen."));
            return;
        }
        if( !parametrit.value("kohdistukset").isArray()) {
            op->virhe(QObject::tr("Parametri kohdistukset puuttuu tai ei ole lista."));
            return;
        }
        const QJsonArray taulu = parametrit.value("kohdistukset").toArray();
        if( taulu.isEmpty() || taulu.size() > MAKS_KOHDISTUKSIA) {
            op->virhe(QObject::tr("Kohdistuksia pitää olla 1–%1.").arg(MAKS_KOHDISTUKSIA));
            return;
        }
        QList<KohdistusSyote> kohdistukset;
        QString virhe;
        for(int i = 0; i < taulu.size(); i++) {
            const QString kuka = QObject::tr("kohdistukset[%1]").arg(i);
            if( !taulu.at(i).isObject()) {
                op->virhe(QObject::tr("%1: pitää olla olio.").arg(kuka));
                return;
            }
            const QJsonObject o = taulu.at(i).toObject();
            KohdistusSyote k;
            if( annettu(o, "pankkivienti_id") && (!kokonaisluku(o.value("pankkivienti_id"), k.pankkiId) || k.pankkiId <= 0)) {
                op->virhe(QObject::tr("%1: pankkivienti_id on virheellinen.").arg(kuka));
                return;
            }
            if( annettu(o, "rivi") && (!kokonaisluku(o.value("rivi"), k.rivi) || k.rivi <= 0)) {
                op->virhe(QObject::tr("%1: rivi on virheellinen (1..n).").arg(kuka));
                return;
            }
            if( !k.pankkiId && !k.rivi) {
                op->virhe(QObject::tr("%1: anna pankkivienti_id tai rivi.").arg(kuka));
                return;
            }
            if( annettu(o, "rivin_summa")) {
                if( !etumerkillinen(o.value("rivin_summa"), k.rivinSumma)) {
                    op->virhe(QObject::tr("%1: rivin_summa on virheellinen.").arg(kuka));
                    return;
                }
                k.onRivinSumma = true;
            }
            if( annettu(o, "summa")) {
                op->virhe(QObject::tr("%1: anna rivin tarkistussumma nimellä rivin_summa (summa on vain osat-listassa).").arg(kuka));
                return;
            }
            if( !lueKohdistus(o, k.osat, virhe, kuka)) {
                op->virhe(virhe);
                return;
            }
            kohdistukset.append(k);
        }
        const bool kuivaharjoitus = totuus(parametrit, "kuivaharjoitus", true);

        TositeMuokkaus::lataa(tositeId, [op, kohdistukset, kuivaharjoitus](Ptr m, const QString& virhe) {
            if( !m) { op->virhe(virhe); return; }
            if( !op->samaKirjanpito()) { op->virhe(vaihtui()); return; }
            kasittele(op, m, kohdistukset, kuivaharjoitus);
        });
    }

private:
    static void kasittele(OpPtr op, Ptr m, const QList<KohdistusSyote>& kohdistukset, bool kuivaharjoitus)
    {
        if( m->tyyppi() != TositeTyyppi::TILIOTE) {
            op->virhe(QObject::tr("Tosite %1 ei ole tiliote (tyyppi %2).").arg(m->tunnus()).arg(m->tyyppi()));
            return;
        }
        const QList<TositeVienti> viennit = m->viennit();
        const QVariantMap tiliotetieto = m->tosite()->data(Tosite::TILIOTE).toMap();
        int pankkitili = tiliotetieto.value("tili").toInt();
        if( !pankkitili && !viennit.isEmpty()) {
            Tili* eka = kp()->tilit()->tili(viennit.first().tili());
            if( eka && eka->onko(TiliLaji::PANKKITILI))
                pankkitili = eka->numero();
        }
        if( !pankkitili || !kp()->tilit()->tili(pankkitili)) {
            op->virhe(QObject::tr("Tiliotteen %1 pankkitiliä ei voitu päätellä.").arg(m->tunnus()));
            return;
        }
        const QList<OteRivi> rivit = ryhmitteleTiliote(viennit, pankkitili);

        // Kohdistukset riveille
        QMap<int, int> riviKohdistus;        // rivin indeksi -> kohdistuksen indeksi
        QList<int> eraIdt;
        for(int k = 0; k < kohdistukset.size(); k++) {
            const KohdistusSyote& ks = kohdistukset.at(k);
            const QString kuka = QObject::tr("kohdistukset[%1]").arg(k);
            int indeksi = -1;
            if( ks.pankkiId) {
                for(int r = 0; r < rivit.size(); r++) {
                    if( rivit.at(r).pankkiIndeksi >= 0 && viennit.at(rivit.at(r).pankkiIndeksi).id() == ks.pankkiId) {
                        indeksi = r;
                        break;
                    }
                }
                if( indeksi < 0) {
                    op->virhe(QObject::tr("%1: pankkivientiä %2 ei ole tiliotteen %3 rivien pankkivientinä.")
                                  .arg(kuka).arg(ks.pankkiId).arg(m->tunnus()));
                    return;
                }
                if( ks.rivi && ks.rivi != indeksi + 1) {
                    op->virhe(QObject::tr("%1: pankkivienti %2 on rivillä %3, ei rivillä %4.").arg(kuka).arg(ks.pankkiId).arg(indeksi + 1).arg(ks.rivi));
                    return;
                }
            } else {
                if( ks.rivi > rivit.size()) {
                    op->virhe(QObject::tr("%1: tiliotteella on vain %2 riviä.").arg(kuka).arg(rivit.size()));
                    return;
                }
                indeksi = ks.rivi - 1;
            }
            const OteRivi& rivi = rivit.at(indeksi);
            if( rivi.pankkiIndeksi < 0) {
                op->virhe(QObject::tr("%1: rivillä %2 ei ole pankkivientiä, joten sitä ei voi kohdistaa.").arg(kuka).arg(rivi.numero));
                return;
            }
            const TositeVienti& pankki = viennit.at(rivi.pankkiIndeksi);
            if( pankki.tili() != pankkitili) {
                op->virhe(QObject::tr("%1: rivin %2 pankkivienti on tilillä %3, ei tiliotteen tilillä %4.")
                              .arg(kuka).arg(rivi.numero).arg(pankki.tili()).arg(pankkitili));
                return;
            }
            const qlonglong summa = pankki.debetSnt() - pankki.kreditSnt();
            if( ks.onRivinSumma && ks.rivinSumma != summa) {
                op->virhe(QObject::tr("%1: rivin %2 summa on %3, ei %4. Tarkista rivi.")
                              .arg(kuka).arg(rivi.numero)
                              .arg(McpVahvistusDialogi::euroa(summa), McpVahvistusDialogi::euroa(ks.rivinSumma)));
                return;
            }
            if( riviKohdistus.contains(indeksi)) {
                op->virhe(QObject::tr("%1: rivi %2 on kohdistuksissa useammin kuin kerran; jaa rivi osat-listalla.").arg(kuka).arg(rivi.numero));
                return;
            }
            riviKohdistus.insert(indeksi, k);
            for(const auto& osa : ks.osat)
                if( osa.eraId > 0 && !eraIdt.contains(osa.eraId)) eraIdt.append(osa.eraId);
        }

        haeErat(eraIdt, [op, m, kohdistukset, kuivaharjoitus, rivit, riviKohdistus, pankkitili]
                (const QMap<int, EraTieto>& erat, const QStringList& eraEsteet, const QString& virhe) {
            if( !virhe.isEmpty()) { op->virhe(virhe); return; }
            if( !op->samaKirjanpito() || !m->samaKirjanpito()) { op->virhe(vaihtui()); return; }
            if( !eraEsteet.isEmpty()) {
                op->virhe(QObject::tr("Kohdistusta ei voi tehdä. Mitään ei tallennettu:\n- %1").arg(eraEsteet.join(QStringLiteral("\n- "))));
                return;
            }
            muodosta(op, m, kohdistukset, kuivaharjoitus, rivit, riviKohdistus, pankkitili, erat);
        });
    }

    static void muodosta(OpPtr op, Ptr m, const QList<KohdistusSyote>& kohdistukset, bool kuivaharjoitus,
                         const QList<OteRivi>& rivit, const QMap<int, int>& riviKohdistus, int pankkitili,
                         const QMap<int, EraTieto>& erat)
    {
        const QList<TositeVienti> viennit = m->viennit();
        const bool kirjanpidossa = m->alkuperainenTila() >= Tosite::KIRJANPIDOSSA;

        QList<TositeVienti> uusiLista;
        QList<TositeVienti> uudetVastat;
        QMap<int, qlonglong> poistuvat;         // erä -> poistuvien vientien vaikutus (/erat-saldossa)
        QList<TositeMuokkaus::EraMuutos> eraMuutokset;
        QSet<int> kasiteltavat;
        QStringList varoitukset;
        QJsonArray riviJsonit;
        QStringList yhteenveto;

        for(int r = 0; r < rivit.size(); r++) {
            const OteRivi& rivi = rivit.at(r);
            if( !riviKohdistus.contains(r)) {
                for(int i : rivi.indeksit)
                    uusiLista.append(viennit.at(i));
                continue;
            }
            const KohdistusSyote& ks = kohdistukset.at(riviKohdistus.value(r));
            const QString kuka = QObject::tr("Rivi %1").arg(rivi.numero);
            TositeVienti pankki = viennit.at(rivi.pankkiIndeksi);

            RivinKohdistus k;
            QString virhe;
            if( !laskeVastaviennit(pankki, ks.osat, erat, k, virhe, kuka)) {
                op->virhe(virhe);
                return;
            }
            // Pankkiviennistä päivitetään vain rivityyppi (kuten TilioteKirjausRivi::viennit)
            const int uusiTyyppi = k.rivityyppi + TositeVienti::VASTAKIRJAUS;
            if( pankki.tyyppi() != uusiTyyppi)
                pankki.setTyyppi(uusiTyyppi);
            uusiLista.append(pankki);
            uusiLista.append(k.viennit);
            uudetVastat.append(k.viennit);
            varoitukset << k.varoitukset;

            QJsonArray ennen;
            for(int i : rivi.indeksit) {
                if( i == rivi.pankkiIndeksi)
                    continue;
                const TositeVienti& vanha = viennit.at(i);
                ennen.append(TositeMuokkaus::vientiJson(vanha));
                if( vanha.id()) {
                    kasiteltavat.insert(vanha.id());
                    TositeMuokkaus::EraMuutos e;
                    e.vientiId = vanha.id();
                    e.vanhaTili = e.uusiTili = vanha.tili();
                    e.vanhaEra = e.uusiEra = vanha.eraId();
                    e.poistetaan = true;
                    eraMuutokset.append(e);
                }
                if( kirjanpidossa && vanha.eraId() > 0 && erat.contains(vanha.eraId())
                    && vanha.tili() == erat.value(vanha.eraId()).tili)
                    poistuvat[vanha.eraId()] += avoinVaikutus(vanha, vanha.tili());
            }
            QJsonArray jalkeen;
            for(const auto& v : k.viennit)
                jalkeen.append(TositeMuokkaus::vientiJson(v));

            QJsonObject ro = oteRiviJson(rivi, viennit);
            ro.insert("rivityyppi", rivityyppiTeksti(k.rivityyppi));
            ro.insert("vastaviennit_ennen", ennen);
            ro.insert("vastaviennit_jalkeen", jalkeen);
            if( ennen.isEmpty())
                ro.insert("huom", QObject::tr("Rivillä ei ollut vastavientiä."));
            riviJsonit.append(ro);

            QStringList kohteet;
            for(const auto& osa : ks.osat) {
                if( osa.eraId > 0)
                    kohteet << QObject::tr("erä %1 %2").arg(osa.eraId).arg(erat.value(osa.eraId).selite);
                else
                    kohteet << tiliTeksti(osa.tili);
            }
            yhteenveto << QObject::tr("Rivi %1: %2 %3 %4 → %5")
                              .arg(rivi.numero)
                              .arg(pvmTeksti(pankki.pvm()), McpVahvistusDialogi::euroa(pankki.debetSnt() - pankki.kreditSnt()),
                                   pankki.kumppaniNimi().isEmpty() ? pankki.selite() : pankki.kumppaniNimi(),
                                   kohteet.join(", "));
        }

        QStringList esteet;
        const QJsonArray eraLista = tarkistaEraSaldot(erat, poistuvat, uudetVastat, true, esteet, varoitukset);
        lisaaEraMuutokset(uudetVastat, eraMuutokset);

        m->salliKentanMuutos(QStringLiteral("tyyppi"));
        m->salliJohdettuKumppani(true);
        m->salliKeskeneraisetEnnallaan(true);
        m->asetaViennit(uusiLista);

        TositeMuokkaus::tarkistaErat(eraMuutokset, kasiteltavat,
            [op, m, kuivaharjoitus, esteet, varoitukset, eraLista, riviJsonit, yhteenveto, pankkitili, kohdistukset]
            (const QStringList& eraEsteet, const QString& virhe) {
                if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                if( !op->samaKirjanpito() || !m->samaKirjanpito()) { op->virhe(vaihtui()); return; }
                QStringList kaikkiEsteet = esteet;
                kaikkiEsteet << eraEsteet << m->esteet();
                kaikkiEsteet.removeDuplicates();
                if( !kaikkiEsteet.isEmpty()) {
                    op->virhe(QObject::tr("Tiliotetta %1 ei voi kohdistaa näin. Mitään ei tallennettu:\n- %2")
                                  .arg(m->tunnus(), kaikkiEsteet.join(QStringLiteral("\n- "))));
                    return;
                }
                if( !m->onkoMuutoksia()) {
                    op->lopeta(McpTulos::ok(QJsonObject{
                        {"tallennettu", false},
                        {"rivit", riviJsonit},
                        {"ohje", QObject::tr("Rivit ovat jo kohdistettu pyydetyllä tavalla. Mitään ei tallennettu.")}
                    }));
                    return;
                }

                QJsonObject tulos;
                tulos.insert("tosite", tositeJson(m, varoitukset));
                tulos.insert("pankkitili", pankkitili);
                tulos.insert("kohdistuksia", static_cast<int>(kohdistukset.size()));
                tulos.insert("rivit", riviJsonit);
                if( !eraLista.isEmpty()) tulos.insert("erat", eraLista);

                if( kuivaharjoitus) {
                    tulos.insert("kuivaharjoitus", true);
                    tulos.insert("tallennettu", false);
                    tulos.insert("ohje", kuivaharjoitusOhje(QStringLiteral("tiliote_kohdista")));
                    op->lopeta(McpTulos::ok(tulos));
                    return;
                }

                McpVahvistus v = perusVahvistus(
                    QObject::tr("Vahvista tiliotteen kohdistus (MCP)"),
                    QObject::tr("<b>Tekoälyavustaja pyytää kohdistamaan %1 riviä tiliotteella %2.</b><br>"
                                "Vain rivien vastaviennit muuttuvat; pankkivientien summat säilyvät. "
                                "Alkuperäinen tosite varmuuskopioidaan JSON-tiedostoon ennen tallennusta.")
                        .arg(kohdistukset.size()).arg(m->tunnus().toHtmlEscaped()),
                    QObject::tr("Tallenna kohdistukset"));
                v.tiedot.append(qMakePair(QObject::tr("Tosite"), QObject::tr("%1 (id %2)").arg(m->tunnus()).arg(m->id())));
                v.tiedot.append(qMakePair(QObject::tr("Tila"), Tosite::tilateksti(m->alkuperainenTila())));
                v.tiedot.append(qMakePair(QObject::tr("Pankkitili"), tiliTeksti(pankkitili)));
                v.tiedot.append(qMakePair(QObject::tr("Otsikko"), m->otsikko()));
                m->lisaaVahvistukseen(v);
                QStringList kaikkiVaroitukset = varoitukset;
                kaikkiVaroitukset << m->varoitukset();
                kaikkiVaroitukset.removeDuplicates();
                v.varoitukset = kaikkiVaroitukset;
                QStringList html;
                for(const QString& rivi : yhteenveto)
                    html << rivi.toHtmlEscaped();
                v.lisatieto = html.join(QStringLiteral("<br>")) + QStringLiteral("<br>") + summaTeksti(m).toHtmlEscaped();
                vahvistaJaTallenna(op, m, v, QStringLiteral("tiliote_kohdista"), tulos);
            });
    }
};

} // namespace

void rekisteroiLisaysTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new TositeLisaaTyokalu);
    lista.append(new TilioteKohdistaTyokalu);
}
