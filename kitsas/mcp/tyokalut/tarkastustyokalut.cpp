/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Kirjanpidon tarkastus (vain luku):
 *   tarkasta_kirjanpito
 *
 * Käytetyt reitit (vastausmuodot sqlite/routes/*.cpp, pilvi palauttaa saman muodon):
 *   /saldot?pvm&tase                 -> { "tilinumero": saldo }  (1-alkuiset debet - kredit, muut kredit - debet;
 *                                       mukana edellisten ja kuluvan kauden tulos -tilit)
 *   /saldot?pvm&alkupvm&tuloslaskelma -> { "tilinumero": kredit - debet }
 *       (Huom: /saldot?tili=N on SQLitessä rikki tulostileille, joten sitä ei käytetä.)
 *   /viennit?alkupvm&loppupvm        -> [ { id, pvm, tili, debet, kredit, selite, alvkoodi, alvprosentti,
 *                                         tosite: {id, pvm, tunniste, sarja, tyyppi}, kumppani: {id, nimi},
 *                                         era: {id, ...}, liitteita } ]
 *       Haetaan kuukausittain, jotta yksittäinen kysely pysyy aikakatkaisun (30 s) sisällä.
 *       SQLite jättää nolla- ja tyhjäarvoiset kentät pois.
 *   /tositteet?alkupvm&loppupvm      -> [ { id, pvm, tyyppi, tila, tunniste, sarja, otsikko, kumppani, summa, liitteita } ]
 *       &luonnos, &saapuneet, &poistetut rajaavat tilan mukaan.
 *   /tositteet/{id}                  -> tosite viennit-listoineen (epätasapainon vahvistus)
 *   /erat/erittely?alkaa&loppuu      -> { "<tili><T|E|M|S|X>": ... } kuten tase-erittelyraportissa:
 *       T = lista {era:{...}, ennen, kausi, saldo}; erittelemättömillä era puuttuu
 *       E = lista {id, ..., eur}; erittelemättömillä id puuttuu
 *       X = tiliöimättömät viennit {eur, viennit}
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"

#include "db/kirjanpito.h"
#include "db/yhteysmodel.h"
#include "db/asetusmodel.h"
#include "db/tilikausimodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tilityyppimodel.h"
#include "db/tositetyyppimodel.h"
#include "model/tosite.h"
#include "model/euro.h"
#include "kitsas.h"

#include <QElapsedTimer>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <algorithm>
#include <functional>
#include <memory>
#include <utility>

namespace {

// ---------------------------------------------------------------------------
// Vakiot
// ---------------------------------------------------------------------------

/** Yhtä aikaa käynnissä olevien reittikyselyjen enimmäismäärä */
constexpr int RINNAKKAISIA = 4;
/** Uusia kyselyjä ei aloiteta tämän jälkeen (kysely voi kestää vielä 30 s) */
constexpr qint64 KYSELYT_ALOITETTAVA_MS = 55000;
/** Epätasapainon vahvistuskyselyjä ei aloiteta tämän jälkeen */
constexpr qint64 VAHVISTUS_ALOITETTAVA_MS = 58000;
/** Yhden tarkastustyypin löydöksiä palautetaan enintään näin monta */
constexpr int LOYDOKSIA_TYYPPIA_KOHDEN = 200;
/** Epätasapainoisista tositteista vahvistetaan hakemalla koko tosite enintään näin monta */
constexpr int VAHVISTETTAVIA_ENINTAAN = 30;
/** Koosteisiin liitettävien esimerkkitositteiden määrä */
constexpr int ESIMERKKEJA = 5;
/** Puuttuvia tositenumeroita listataan sarjaa kohden enintään */
constexpr int PUUTTUVIA_NUMEROITA = 50;

enum Vakavuus { VIRHE = 0, VAROITUS = 1, HUOMIO = 2 };

const QStringList& kaikkiTarkastukset()
{
    static const QStringList lista{
        "tase_tasmaa", "epatasapaino", "tuntematon_tili", "passiivinen_tili",
        "poikkeava_etumerkki", "tuplakirjaus", "liitteeton", "erittelemattomat",
        "alv", "vanhat_luonnokset", "saapuneet", "numerointi"
    };
    return lista;
}

QString vakavuusTeksti(int vakavuus)
{
    switch (vakavuus) {
    case VIRHE: return QStringLiteral("virhe");
    case VAROITUS: return QStringLiteral("varoitus");
    default: return QStringLiteral("huomio");
    }
}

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

/** Rahasumma sentteinä: reitti voi palauttaa merkkijonon, luvun tai Euro-olion */
qlonglong sentit(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return 0;
    if( arvo.typeId() == qMetaTypeId<Euro>())
        return arvo.value<Euro>().cents();
    return McpApu::sentteina(arvo);
}

double euroa(qlonglong sentit)
{
    return McpApu::euro(McpApu::sentitEuroiksi(sentit));
}

QString euroTeksti(qlonglong sentit)
{
    return QString::number(sentit / 100.0, 'f', 2) + QStringLiteral(" €");
}

QDate paiva(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return QDate();
    const QDate pvm = arvo.toDate();
    if( pvm.isValid())
        return pvm;
    return QDate::fromString(arvo.toString().left(10), Qt::ISODate);
}

QString pvmTeksti(const QVariant& arvo)
{
    const QDate pvm = paiva(arvo);
    return pvm.isValid() ? pvm.toString(Qt::ISODate) : QString();
}

QString kumppaninNimi(const QVariant& kumppani)
{
    if( kumppani.typeId() == QMetaType::QVariantMap)
        return kumppani.toMap().value("nimi").toString();
    return kumppani.toString();
}

/** Kumppanin vertailuavain: id, jos tiedossa, muuten nimi pienillä kirjaimilla */
QString kumppaninAvain(const QVariant& kumppani)
{
    if( kumppani.typeId() == QMetaType::QVariantMap) {
        const QVariantMap map = kumppani.toMap();
        if( map.value("id").toInt())
            return QStringLiteral("#") + QString::number(map.value("id").toInt());
        return map.value("nimi").toString().trimmed().toLower();
    }
    return kumppani.toString().trimmed().toLower();
}

QString tyypinNimi(int koodi)
{
    TositeTyyppiModel* tyypit = kp()->tositeTyypit();
    return tyypit ? tyypit->nimi(koodi) : QString();
}

/** Tositteen tunnistetiedot viennistä tai tositeluettelon rivistä */
struct TositeTieto
{
    int id = 0;
    int tunniste = 0;
    int tyyppi = 0;
    QString tunnus;
    QString pvm;
};

TositeTieto tositeMapista(const QVariantMap& map)
{
    TositeTieto t;
    t.id = map.value("id").toInt();
    t.tunniste = map.value("tunniste").toInt();
    t.tyyppi = map.value("tyyppi").toInt();
    const QDate pvm = paiva(map.value("pvm"));
    t.pvm = pvm.isValid() ? pvm.toString(Qt::ISODate) : QString();
    if( t.tunniste)
        t.tunnus = kp()->tositeTunnus(t.tunniste, pvm, map.value("sarja").toString());
    return t;
}

TositeTieto tositeVienista(const QVariantMap& vienti)
{
    const QVariant tositeArvo = vienti.value("tosite");
    if( tositeArvo.typeId() != QMetaType::QVariantMap) {
        TositeTieto t;
        t.id = tositeArvo.toInt();
        t.pvm = pvmTeksti(vienti.value("pvm"));
        return t;
    }
    TositeTieto t = tositeMapista(tositeArvo.toMap());
    if( t.pvm.isEmpty())
        t.pvm = pvmTeksti(vienti.value("pvm"));
    return t;
}

void lisaaTosite(QJsonObject& json, const TositeTieto& tosite)
{
    if( tosite.id)
        json.insert("tosite_id", tosite.id);
    if( tosite.tunniste)
        json.insert("tunniste", tosite.tunniste);
    if( !tosite.tunnus.isEmpty())
        json.insert("tositetunnus", tosite.tunnus);
    if( !tosite.pvm.isEmpty() && !json.contains("pvm"))
        json.insert("pvm", tosite.pvm);
}

QJsonObject tositeEsimerkki(const TositeTieto& tosite)
{
    QJsonObject json{{"tosite_id", tosite.id}};
    if( !tosite.tunnus.isEmpty())
        json.insert("tositetunnus", tosite.tunnus);
    if( !tosite.pvm.isEmpty())
        json.insert("pvm", tosite.pvm);
    return json;
}

QString tositeKuvaus(const TositeTieto& tosite)
{
    if( !tosite.tunnus.isEmpty())
        return QObject::tr("Tosite %1 (id %2)").arg(tosite.tunnus).arg(tosite.id);
    return QObject::tr("Tosite id %1").arg(tosite.id);
}

QJsonObject tiliJson(int numero)
{
    return QJsonObject{{"numero", numero}, {"nimi", McpApu::tilinNimi(numero)}};
}

/** ALV-koodin laji: 1 = myynti, 2 = osto, 0 = muu */
int alvPerhe(int koodi)
{
    if( koodi <= 0 || koodi >= 100)
        return 0;
    if( (koodi >= 11 && koodi <= 19) || koodi == AlvKoodi::ENNAKKOLASKU_MYYNTI)
        return 1;
    if( koodi >= 21 && koodi <= 29)
        return 2;
    return 0;
}

QString alvPerheTeksti(int perhe)
{
    return perhe == 1 ? QObject::tr("myynnin") : QObject::tr("ostojen");
}

/** Tositetyypit, joilla liitettä (kuittia, laskua, tiliotetta) odotetaan */
bool liiteOdotetaan(int tyyppi)
{
    switch (tyyppi) {
    case TositeTyyppi::MENO:
    case TositeTyyppi::SAAPUNUTVERKKOLASKU:
    case TositeTyyppi::KULULASKU:
    case TositeTyyppi::TULO:
    case TositeTyyppi::MYYNTILASKU:
    case TositeTyyppi::HYVITYSLASKU:
    case TositeTyyppi::TILIOTE:
    case TositeTyyppi::PALKKA:
        return true;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
// Kyselyjono: rajoitettu rinnakkaisuus ja aikaraja
// ---------------------------------------------------------------------------

struct Jono
{
    struct Kysely {
        QString polku;
        McpKutsu::Attribuutit attribuutit;
        McpKutsu::Ok ok;
        McpKutsu::Virhe virhe;
    };

    QList<Kysely> odottavat;
    int kaynnissa = 0;
    bool paattynyt = false;
    qint64 takaraja = KYSELYT_ALOITETTAVA_MS;
    std::shared_ptr<QElapsedTimer> kello;
    std::function<void()> valmis;
};

void ajaJono(std::shared_ptr<Jono> jono)
{
    while( jono->kaynnissa < RINNAKKAISIA && !jono->odottavat.isEmpty()) {
        const Jono::Kysely kysely = jono->odottavat.takeFirst();
        if( jono->kello->elapsed() > jono->takaraja) {
            kysely.virhe(QObject::tr("Kyselyä ei aloitettu, koska tarkastuksen aikaraja lähestyi."));
            continue;
        }
        jono->kaynnissa++;
        const McpKutsu::Ok ok = kysely.ok;
        const McpKutsu::Virhe virhe = kysely.virhe;
        McpKutsu::hae(kysely.polku, kysely.attribuutit,
            [jono, ok](const QVariant& vastaus) {
                ok(vastaus);
                jono->kaynnissa--;
                ajaJono(jono);
            },
            [jono, virhe](const QString& viesti) {
                virhe(viesti);
                jono->kaynnissa--;
                ajaJono(jono);
            });
    }
    if( !jono->paattynyt && jono->kaynnissa == 0 && jono->odottavat.isEmpty()) {
        jono->paattynyt = true;
        std::function<void()> valmis = jono->valmis;
        jono->valmis = nullptr;     // Puretaan viittaus tarkastuksen tilaan
        if( valmis)
            valmis();
    }
}

// ---------------------------------------------------------------------------
// Tarkastuksen tila
// ---------------------------------------------------------------------------

struct Loydos
{
    int vakavuus = HUOMIO;
    int tyyppiIndeksi = 0;
    QString jarjestys;
    QJsonObject json;
};

struct Epatasapaino
{
    TositeTieto tosite;
    qlonglong debet = 0;
    qlonglong kredit = 0;
    bool vahvistettu = false;
    bool vahvistusEpaonnistui = false;
};

struct Tarkastus
{
    Tilikausi kausi;
    QStringList valitut;
    int vahimmaisTaso = HUOMIO;
    bool alvVelvollinen = false;
    bool tositeOikeus = false;
    int raja = 100;
    int siirtyma = 0;
    McpValmis valmis;
    std::shared_ptr<QElapsedTimer> kello;

    // Kyselyjen tulokset
    QVariant tase;
    QVariant tulos;
    QVariant tositteet;
    QVariant poistetut;
    QVariant luonnokset;
    QVariant saapuneet;
    QVariant erittely;
    QVariantList viennit;
    bool viennitHaettu = false;
    int vientienMaara = 0;
    int vientiKuukausia = 0;
    QStringList puuttuvatKuukaudet;
    QString vientiVirhe;
    QMap<QString, QString> virheet;     // kyselyn nimi -> virheilmoitus

    // Tulokset
    QList<Loydos> loydokset;
    QMap<QString, int> maarat;          // tyyppi -> löydösten määrä
    QMap<QString, int> palautettu;      // tyyppi -> listattujen määrä
    QMap<QString, int> katkaistut;      // tyyppi -> rajan yli jääneet
    int tasoMaarat[3] = {0, 0, 0};
    QJsonArray ohitetut;
    QJsonArray huomautukset;
    QStringList ajetut;

    QList<Epatasapaino> epatasapainot;
    bool tilitonVientiLoytyi = false;

    bool valittu(const QString& tarkastus) const { return valitut.contains(tarkastus); }

    void ohita(const QString& tarkastus, const QString& syy)
    {
        if( !valittu(tarkastus))
            return;
        valitut.removeAll(tarkastus);
        ohitetut.append(QJsonObject{{"tarkastus", tarkastus}, {"syy", syy}});
    }

    /** Merkitsee tarkastuksen ajetuksi; palauttaa false, jos se pitää ohittaa kyselyvirheen vuoksi */
    bool aloita(const QString& tarkastus, const QStringList& kyselyt)
    {
        if( !valittu(tarkastus))
            return false;
        for(const QString& kysely : kyselyt) {
            const QString virhe = kysely == QLatin1String("viennit") ? vientiVirhe : virheet.value(kysely);
            if( !virhe.isEmpty()) {
                ohita(tarkastus, QObject::tr("Tietojen haku epäonnistui (%1): %2").arg(kysely, virhe));
                return false;
            }
        }
        if( !ajetut.contains(tarkastus))
            ajetut.append(tarkastus);
        return true;
    }

    void lisaa(int vakavuus, const QString& tyyppi, const QString& jarjestys, QJsonObject json)
    {
        if( vakavuus > vahimmaisTaso)
            return;
        maarat[tyyppi] += 1;
        tasoMaarat[vakavuus] += 1;
        if( palautettu.value(tyyppi) >= LOYDOKSIA_TYYPPIA_KOHDEN) {
            katkaistut[tyyppi] += 1;
            return;
        }
        palautettu[tyyppi] += 1;

        QJsonObject ulos{{"vakavuus", vakavuusTeksti(vakavuus)}, {"tyyppi", tyyppi}};
        for(auto iter = json.constBegin(); iter != json.constEnd(); ++iter)
            ulos.insert(iter.key(), iter.value());

        Loydos loydos;
        loydos.vakavuus = vakavuus;
        loydos.tyyppiIndeksi = static_cast<int>(kaikkiTarkastukset().indexOf(tyyppi));
        loydos.jarjestys = jarjestys;
        loydos.json = ulos;
        loydokset.append(loydos);
    }
};

using TarkastusPtr = std::shared_ptr<Tarkastus>;

/** Saldovastaus tilinumero -> sentit */
QMap<int, qlonglong> saldoKartta(const QVariant& vastaus)
{
    QMap<int, qlonglong> saldot;
    const QVariantMap map = vastaus.toMap();
    for(auto iter = map.constBegin(); iter != map.constEnd(); ++iter) {
        bool ok = false;
        const int numero = iter.key().toInt(&ok);
        if( ok)
            saldot[numero] += sentit(iter.value());
    }
    return saldot;
}

// ---------------------------------------------------------------------------
// Tarkastukset
// ---------------------------------------------------------------------------

void tarkastaTase(Tarkastus& t)
{
    if( !t.aloita("tase_tasmaa", {"tase"}))
        return;

    const QMap<int, qlonglong> saldot = saldoKartta(t.tase);
    qlonglong vastaavaa = 0;
    qlonglong vastattavaa = 0;
    for(auto iter = saldot.constBegin(); iter != saldot.constEnd(); ++iter) {
        if( QString::number(iter.key()).startsWith(QChar('1')))
            vastaavaa += iter.value();
        else
            vastattavaa += iter.value();
    }
    const QString loppu = t.kausi.paattyy().toString(Qt::ISODate);

    if( vastaavaa != vastattavaa) {
        t.lisaa(VIRHE, "tase_tasmaa", loppu, QJsonObject{
            {"kuvaus", QObject::tr("Tase ei täsmää %1: vastaavaa %2, vastattavaa (sis. tilikauden tuloksen) %3, ero %4.")
                           .arg(loppu, euroTeksti(vastaavaa), euroTeksti(vastattavaa), euroTeksti(vastaavaa - vastattavaa))},
            {"pvm", loppu},
            {"summa", euroa(vastaavaa - vastattavaa)},
            {"vastaavaa", euroa(vastaavaa)},
            {"vastattavaa", euroa(vastattavaa)},
            {"korjausehdotus", QObject::tr("Etsi syy epatasapaino-tarkastuksella (debet ≠ kredit -tositteet) ja kirjauksista suoraan "
                                           "tilikauden tulos -tilille. Korjaa tositteet työkalulla tosite_korjaa tai kirjaa "
                                           "oikaisu työkalulla korjaustosite_luo.")}
        });
    }

    // Tilikauden tulos taseessa vs. tuloslaskelma
    const int kaudenTulosTili = kp()->tilit()->tiliTyypilla(TiliLaji::KAUDENTULOS).numero();
    if( kaudenTulosTili && t.virheet.value("tulos").isEmpty() && t.tulos.isValid() && saldot.contains(kaudenTulosTili)) {
        const QMap<int, qlonglong> tulosSaldot = saldoKartta(t.tulos);
        qlonglong tulos = 0;
        for(auto iter = tulosSaldot.constBegin(); iter != tulosSaldot.constEnd(); ++iter)
            tulos += iter.value();
        const qlonglong taseessa = saldot.value(kaudenTulosTili);
        if( tulos != taseessa) {
            t.lisaa(VAROITUS, "tase_tasmaa", loppu, QJsonObject{
                {"kuvaus", QObject::tr("Taseen tilikauden tulos (tili %1: %2) poikkeaa tuloslaskelman tuloksesta (%3).")
                               .arg(kaudenTulosTili).arg(euroTeksti(taseessa), euroTeksti(tulos))},
                {"tili", tiliJson(kaudenTulosTili)},
                {"summa", euroa(taseessa - tulos)},
                {"korjausehdotus", QObject::tr("Tarkista kirjaukset tilikauden tulos -tilille ja tilikartan tulostilit.")}
            });
        }
    }

    // Suorat kirjaukset tilikauden tulos -tilille
    if( kaudenTulosTili && t.viennitHaettu) {
        for(const QVariant& item : std::as_const(t.viennit)) {
            const QVariantMap vienti = item.toMap();
            if( vienti.value("tili").toInt() != kaudenTulosTili)
                continue;
            const TositeTieto tosite = tositeVienista(vienti);
            const qlonglong summa = sentit(vienti.value("debet")) - sentit(vienti.value("kredit"));
            QJsonObject json{
                {"kuvaus", QObject::tr("%1: vienti suoraan tilikauden tulos -tilille %2. Tilikauden tulos lasketaan "
                                       "tulostileistä, joten suora kirjaus ei näy taseessa oikein.")
                               .arg(tositeKuvaus(tosite)).arg(kaudenTulosTili)},
                {"vienti_id", vienti.value("id").toInt()},
                {"tili", tiliJson(kaudenTulosTili)},
                {"summa", euroa(summa)},
                {"korjausehdotus", QObject::tr("Siirrä vienti oikealle tilille työkalulla tosite_korjaa "
                                               "(tilikauden tulos kirjautuu tilinpäätöksessä automaattisesti).")}
            };
            lisaaTosite(json, tosite);
            t.lisaa(VAROITUS, "tase_tasmaa", tosite.pvm, json);
        }
    }
}

void tarkastaEtumerkit(Tarkastus& t)
{
    if( !t.aloita("poikkeava_etumerkki", {"tase", "tulos"}))
        return;

    TiliModel* tilit = kp()->tilit();
    const QString loppu = t.kausi.paattyy().toString(Qt::ISODate);
    const QString ehdotus = QObject::tr("Tarkista tilin viennit työkalulla tilin_viennit. Virheellinen kirjaus korjataan "
                                        "työkalulla tosite_korjaa tai oikaistaan työkalulla korjaustosite_luo.");

    const QMap<int, qlonglong> tase = saldoKartta(t.tase);
    for(auto iter = tase.constBegin(); iter != tase.constEnd(); ++iter) {
        const qlonglong saldo = iter.value();
        if( saldo >= 0)
            continue;
        Tili* tili = tilit->tili(iter.key());
        if( !tili || tili->onko(TiliLaji::OMAPAAOMA))
            continue;

        int taso = -1;
        QString selitys;
        if( tili->onko(TiliLaji::RAHAVARAT)) {
            taso = VAROITUS;
            selitys = QObject::tr("rahatilin (pankki/kassa) saldo on negatiivinen");
        } else if( tili->onko(TiliLaji::VASTAAVAA)) {
            taso = HUOMIO;
            selitys = QObject::tr("vastaavaa-tilillä on kredit-saldo");
        } else if( tili->onko(TiliLaji::VIERASPAAOMA)) {
            const bool vero = tili->onko(TiliLaji::ALVVELKA) || tili->onko(TiliLaji::VEROVELKA);
            taso = vero ? HUOMIO : VAROITUS;
            selitys = QObject::tr("velkatilillä on debet-saldo");
        }
        if( taso < 0)
            continue;

        t.lisaa(taso, "poikkeava_etumerkki", loppu + QString::number(iter.key()), QJsonObject{
            {"kuvaus", QObject::tr("Tili %1 %2: %3 (%4 %5).")
                           .arg(tili->numero()).arg(tili->nimi(), selitys, euroTeksti(saldo), loppu)},
            {"tili", tiliJson(tili->numero())},
            {"summa", euroa(saldo)},
            {"pvm", loppu},
            {"korjausehdotus", ehdotus}
        });
    }

    const QMap<int, qlonglong> tulos = saldoKartta(t.tulos);
    for(auto iter = tulos.constBegin(); iter != tulos.constEnd(); ++iter) {
        const qlonglong saldo = iter.value();      // kredit - debet
        Tili* tili = tilit->tili(iter.key());
        if( !tili || saldo == 0)
            continue;
        QString selitys;
        if( tili->onko(TiliLaji::TULO) && saldo < 0)
            selitys = QObject::tr("tulotilillä on debet-saldo");
        else if( tili->onko(TiliLaji::MENO) && saldo > 0)
            selitys = QObject::tr("kulutilillä on kredit-saldo");
        else
            continue;

        t.lisaa(VAROITUS, "poikkeava_etumerkki", loppu + QString::number(iter.key()), QJsonObject{
            {"kuvaus", QObject::tr("Tili %1 %2: %3 tilikaudella (kredit − debet = %4). Voi olla oikein esim. hyvitysten "
                                   "tai oikaisujen vuoksi, mutta usein kyse on väärästä tilistä tai debet/kredit-vaihdosta.")
                           .arg(tili->numero()).arg(tili->nimi(), selitys, euroTeksti(saldo))},
            {"tili", tiliJson(tili->numero())},
            {"summa", euroa(saldo)},
            {"korjausehdotus", ehdotus}
        });
    }
}

void tarkastaViennit(Tarkastus& t)
{
    const bool epatasapaino = t.aloita("epatasapaino", {"viennit"});
    const bool tuntematon = t.aloita("tuntematon_tili", {"viennit"});
    const bool passiivinen = t.aloita("passiivinen_tili", {"viennit"});
    const bool tupla = t.aloita("tuplakirjaus", {"viennit"});
    const bool alv = t.aloita("alv", {"viennit"});
    if( !epatasapaino && !tuntematon && !passiivinen && !tupla && !alv)
        return;

    TiliModel* tilit = kp()->tilit();

    struct Kooste {
        int maara = 0;
        qlonglong summa = 0;
        QJsonArray esimerkit;
        QSet<int> tositteet;
    };
    struct TuplaVienti {
        TositeTieto tosite;
        int tili = 0;
        qlonglong summa = 0;
        QString kumppani;
        QString pvm;
    };

    QHash<int, Epatasapaino> summat;
    QList<int> tositeJarjestys;
    QMap<int, Kooste> passiiviset;
    QMap<int, Kooste> alvPuuttuu;
    QHash<QString, QList<TuplaVienti>> tuplat;

    auto lisaaKoosteeseen = [](Kooste& kooste, const TositeTieto& tosite, qlonglong summa) {
        kooste.maara++;
        kooste.summa += summa;
        if( tosite.id && !kooste.tositteet.contains(tosite.id)) {
            kooste.tositteet.insert(tosite.id);
            if( kooste.esimerkit.size() < ESIMERKKEJA)
                kooste.esimerkit.append(tositeEsimerkki(tosite));
        }
    };

    for(const QVariant& item : std::as_const(t.viennit)) {
        const QVariantMap vienti = item.toMap();
        const TositeTieto tosite = tositeVienista(vienti);
        const int vientiId = vienti.value("id").toInt();
        const int tilinumero = vienti.value("tili").toInt();
        const qlonglong debet = sentit(vienti.value("debet"));
        const qlonglong kredit = sentit(vienti.value("kredit"));
        const QString pvm = pvmTeksti(vienti.value("pvm"));
        const int alvkoodi = vienti.value("alvkoodi").toInt();
        Tili* tili = tilinumero ? tilit->tili(tilinumero) : nullptr;
        const bool jarjestelma = tosite.tyyppi >= TositeTyyppi::JARJESTELMATOSITE;

        // Epätasapaino: kootaan tositteittain
        if( epatasapaino && tosite.id) {
            if( !summat.contains(tosite.id)) {
                Epatasapaino uusi;
                uusi.tosite = tosite;
                summat.insert(tosite.id, uusi);
                tositeJarjestys.append(tosite.id);
            }
            Epatasapaino& s = summat[tosite.id];
            s.debet += debet;
            s.kredit += kredit;
        }

        // Tuntematon tili
        if( !tili) {
            if( !tilinumero)
                t.tilitonVientiLoytyi = true;
            if( tuntematon) {
                QJsonObject json{
                    {"kuvaus", tilinumero
                         ? QObject::tr("%1: vienti tilille %2, jota ei ole tilikartassa.").arg(tositeKuvaus(tosite)).arg(tilinumero)
                         : QObject::tr("%1: vienti ilman tiliä.").arg(tositeKuvaus(tosite))},
                    {"vienti_id", vientiId},
                    {"summa", euroa(debet - kredit)},
                    {"selite", vienti.value("selite").toString()},
                    {"korjausehdotus", QObject::tr("Vaihda viennille olemassa oleva tili työkalulla tosite_korjaa "
                                                   "(muutokset: vienti_id ja tili) tai lisää tili tilikarttaan Kitsaksessa.")}
                };
                if( tilinumero)
                    json.insert("tili", QJsonObject{{"numero", tilinumero}});
                lisaaTosite(json, tosite);
                t.lisaa(VIRHE, "tuntematon_tili", tosite.pvm, json);
            }
            continue;
        }

        // Piilotettu (ei käytössä oleva) tili
        if( passiivinen && tili->tila() == Tili::TILI_PIILOSSA)
            lisaaKoosteeseen(passiiviset[tilinumero], tosite, debet - kredit);

        // Tuplakirjaus: sama pvm, tili, summa ja kumppani eri tositteilla
        if( tupla && tosite.id && !jarjestelma && debet != kredit) {
            const QString kumppani = kumppaninAvain(vienti.value("kumppani"));
            if( !kumppani.isEmpty()) {
                const QString avain = QStringLiteral("%1|%2|%3|%4").arg(pvm).arg(tilinumero).arg(debet - kredit).arg(kumppani);
                TuplaVienti tv;
                tv.tosite = tosite;
                tv.tili = tilinumero;
                tv.summa = debet - kredit;
                tv.kumppani = kumppaninNimi(vienti.value("kumppani"));
                tv.pvm = pvm;
                tuplat[avain].append(tv);
            }
        }

        // ALV
        if( alv && tosite.tyyppi != TositeTyyppi::TILINAVAUS) {
            if( tili->onko(TiliLaji::ALVSAATAVA) || tili->onko(TiliLaji::ALVVELKA)) {
                if( !alvkoodi && debet != kredit) {
                    QJsonObject json{
                        {"kuvaus", QObject::tr("%1: vienti ALV-tilille %2 %3 ilman ALV-koodia. Vienti ei siirry ALV-laskelmaan.")
                                       .arg(tositeKuvaus(tosite)).arg(tilinumero).arg(tili->nimi())},
                        {"vienti_id", vientiId},
                        {"tili", tiliJson(tilinumero)},
                        {"summa", euroa(debet - kredit)},
                        {"korjausehdotus", QObject::tr("Kirjaa vero tulo- tai menoviennin ALV-koodilla (jolloin Kitsas muodostaa "
                                                       "ALV-viennin) tai aseta viennille oikea ALV-koodi työkalulla tosite_korjaa. "
                                                       "Huomioi, onko kauden ALV-ilmoitus jo annettu.")}
                    };
                    lisaaTosite(json, tosite);
                    t.lisaa(VAROITUS, "alv", tosite.pvm, json);
                }
            } else if( tili->onko(TiliLaji::TULOS) && !jarjestelma) {
                const int oletus = tili->alvlaji();
                const int oletusPerhe = alvPerhe(oletus);
                const int vientiPerhe = alvPerhe(alvkoodi);
                if( oletusPerhe && vientiPerhe && oletusPerhe != vientiPerhe) {
                    QJsonObject json{
                        {"kuvaus", QObject::tr("%1: tilillä %2 %3 (oletus ALV-koodi %4) on vienti %5 ALV-koodilla %6.")
                                       .arg(tositeKuvaus(tosite)).arg(tilinumero).arg(tili->nimi()).arg(oletus)
                                       .arg(alvPerheTeksti(vientiPerhe)).arg(alvkoodi)},
                        {"vienti_id", vientiId},
                        {"tili", tiliJson(tilinumero)},
                        {"summa", euroa(debet - kredit)},
                        {"alvkoodi", alvkoodi},
                        {"tilin_alvkoodi", oletus},
                        {"korjausehdotus", QObject::tr("Tarkista tili ja ALV-koodi; korjaa työkalulla tosite_korjaa "
                                                       "(tili tai alvkoodi ja alvprosentti). Huomioi, onko kauden "
                                                       "ALV-ilmoitus jo annettu.")}
                    };
                    lisaaTosite(json, tosite);
                    t.lisaa(VAROITUS, "alv", tosite.pvm, json);
                } else if( oletusPerhe && oletus != AlvKoodi::ALV0 && !alvkoodi && debet != kredit) {
                    lisaaKoosteeseen(alvPuuttuu[tilinumero], tosite, debet - kredit);
                }
            }
        }
    }

    // Epätasapainoiset tositteet (vahvistetaan myöhemmin)
    if( epatasapaino) {
        for(int id : std::as_const(tositeJarjestys)) {
            const Epatasapaino& s = summat[id];
            if( s.debet != s.kredit)
                t.epatasapainot.append(s);
        }
        std::stable_sort(t.epatasapainot.begin(), t.epatasapainot.end(),
                         [](const Epatasapaino& a, const Epatasapaino& b) {
                             return qAbs(a.debet - a.kredit) > qAbs(b.debet - b.kredit);
                         });
    }

    // Piilotetut tilit
    for(auto iter = passiiviset.constBegin(); iter != passiiviset.constEnd(); ++iter) {
        const Kooste& k = iter.value();
        t.lisaa(HUOMIO, "passiivinen_tili", QString::number(iter.key()), QJsonObject{
            {"kuvaus", QObject::tr("Tilillä %1 %2 on %3 vientiä tilikaudella, vaikka tili ei ole käytössä (piilotettu tilikartassa).")
                           .arg(iter.key()).arg(McpApu::tilinNimi(iter.key())).arg(k.maara)},
            {"tili", tiliJson(iter.key())},
            {"vienteja", k.maara},
            {"summa", euroa(k.summa)},
            {"esimerkit", k.esimerkit},
            {"korjausehdotus", QObject::tr("Jos tili on oikea, ota se käyttöön tilikartassa. Muuten siirrä viennit oikealle "
                                           "tilille työkalulla tosite_korjaa.")}
        });
    }

    // ALV-koodi puuttuu tileiltä, joilla on oletus-ALV
    for(auto iter = alvPuuttuu.constBegin(); iter != alvPuuttuu.constEnd(); ++iter) {
        const Kooste& k = iter.value();
        Tili* tili = tilit->tili(iter.key());
        const int oletus = tili ? tili->alvlaji() : 0;
        t.lisaa(HUOMIO, "alv", QString::number(iter.key()), QJsonObject{
            {"kuvaus", QObject::tr("Tilillä %1 %2 on oletuksena ALV-koodi %3, mutta %4 vientiä on kirjattu ilman ALV-koodia. "
                                   "Tämä on oikein vain verottomille erille.")
                           .arg(iter.key()).arg(McpApu::tilinNimi(iter.key())).arg(oletus).arg(k.maara)},
            {"tili", tiliJson(iter.key())},
            {"tilin_alvkoodi", oletus},
            {"vienteja", k.maara},
            {"summa", euroa(k.summa)},
            {"esimerkit", k.esimerkit},
            {"korjausehdotus", QObject::tr("Tarkista esimerkkitositteet. Jos vero puuttuu, korjaa alvkoodi ja alvprosentti "
                                           "työkalulla tosite_korjaa (veron osuus erotettava omaksi ALV-vienniksi).")}
        });
    }

    // Tuplakirjaukset: yksi löydös kutakin tositejoukkoa kohden
    QSet<QString> kasitellytJoukot;
    QList<QString> avaimet = tuplat.keys();
    std::sort(avaimet.begin(), avaimet.end());
    for(const QString& avain : std::as_const(avaimet)) {
        const QList<TuplaVienti>& lista = tuplat[avain];
        QList<int> idt;
        for(const TuplaVienti& tv : lista)
            if( !idt.contains(tv.tosite.id))
                idt.append(tv.tosite.id);
        if( idt.size() < 2)
            continue;
        std::sort(idt.begin(), idt.end());
        QStringList idTekstit;
        for(int id : std::as_const(idt))
            idTekstit.append(QString::number(id));
        const QString joukko = idTekstit.join(QChar(','));
        if( kasitellytJoukot.contains(joukko))
            continue;
        kasitellytJoukot.insert(joukko);

        QJsonArray tositteet;
        QStringList tunnukset;
        QSet<int> lisatyt;
        for(const TuplaVienti& tv : lista) {
            if( lisatyt.contains(tv.tosite.id))
                continue;
            lisatyt.insert(tv.tosite.id);
            tositteet.append(tositeEsimerkki(tv.tosite));
            tunnukset.append(tv.tosite.tunnus.isEmpty() ? QStringLiteral("id %1").arg(tv.tosite.id) : tv.tosite.tunnus);
        }
        const TuplaVienti& eka = lista.first();
        QJsonObject json{
            {"kuvaus", QObject::tr("Mahdollinen tuplakirjaus: tositteilla %1 on sama päivä %2, tili %3, summa %4 ja kumppani %5.")
                           .arg(tunnukset.join(QStringLiteral(", ")), eka.pvm).arg(eka.tili)
                           .arg(euroTeksti(qAbs(eka.summa)), eka.kumppani)},
            {"tili", tiliJson(eka.tili)},
            {"summa", euroa(qAbs(eka.summa))},
            {"kumppani", eka.kumppani},
            {"tositteet", tositteet},
            {"korjausehdotus", QObject::tr("Tarkista tositteet työkalulla tosite. Jos sama tapahtuma on kirjattu kahdesti, "
                                           "poista ylimääräinen tosite Kitsaksessa tai kirjaa vastakirjaus työkalulla "
                                           "korjaustosite_luo.")}
        };
        lisaaTosite(json, eka.tosite);
        json.insert("pvm", eka.pvm);
        t.lisaa(HUOMIO, "tuplakirjaus", eka.pvm, json);
    }
}

void lisaaEpatasapainot(Tarkastus& t)
{
    for(const Epatasapaino& s : std::as_const(t.epatasapainot)) {
        if( s.vahvistettu && s.debet == s.kredit)
            continue;   // Koko tosite onkin tasapainossa (viennit useammalla kaudella)
        QString kuvaus = QObject::tr("%1: debet %2 ≠ kredit %3 (ero %4).")
                             .arg(tositeKuvaus(s.tosite), euroTeksti(s.debet), euroTeksti(s.kredit), euroTeksti(s.debet - s.kredit));
        if( !s.vahvistettu)
            kuvaus += QObject::tr(" Laskettu tilikauden vienneistä; koko tositetta ei tarkistettu, joten osa vienneistä "
                                  "voi olla toisella kaudella.");
        QJsonObject json{
            {"kuvaus", kuvaus},
            {"summa", euroa(s.debet - s.kredit)},
            {"debet", euroa(s.debet)},
            {"kredit", euroa(s.kredit)},
            {"vahvistettu", s.vahvistettu},
            {"korjausehdotus", QObject::tr("Tarkista tosite työkalulla tosite ja korjaa viennit työkalulla tosite_korjaa "
                                           "niin, että debet = kredit (esim. puuttuva vastavienti tai väärä summa).")}
        };
        lisaaTosite(json, s.tosite);
        t.lisaa(s.vahvistettu ? VIRHE : VAROITUS, "epatasapaino", s.tosite.pvm, json);
    }
}

void tarkastaLiitteet(Tarkastus& t)
{
    if( !t.aloita("liitteeton", {"tositteet"}))
        return;

    const QVariantList lista = t.tositteet.toList();
    if( kp()->onkoPilvessa() && !lista.isEmpty()) {
        bool kenttaOn = false;
        for(const QVariant& item : lista) {
            if( item.toMap().contains("liitteita")) {
                kenttaOn = true;
                break;
            }
        }
        if( !kenttaOn) {
            t.ajetut.removeAll("liitteeton");
            t.ohita("liitteeton", QObject::tr("Tositeluettelo ei sisällä liitteiden määrää."));
            return;
        }
    }

    for(const QVariant& item : lista) {
        const QVariantMap map = item.toMap();
        const TositeTieto tosite = tositeMapista(map);
        if( !liiteOdotetaan(tosite.tyyppi) || map.value("liitteita").toInt() > 0)
            continue;
        QJsonObject json{
            {"kuvaus", QObject::tr("%1 (%2, %3) on kirjattu ilman liitettä.")
                           .arg(tositeKuvaus(tosite), tyypinNimi(tosite.tyyppi), map.value("otsikko").toString())},
            {"summa", euroa(sentit(map.value("summa")))},
            {"otsikko", map.value("otsikko").toString()},
            {"korjausehdotus", QObject::tr("Lisää tositteelle kuitti, lasku tai muu tositeaineisto Kitsaksessa "
                                           "(MCP-työkalut eivät lisää liitteitä).")}
        };
        lisaaTosite(json, tosite);
        t.lisaa(HUOMIO, "liitteeton", tosite.pvm, json);
    }
}

void tarkastaNumerointi(Tarkastus& t)
{
    if( !t.aloita("numerointi", {"tositteet"}))
        return;

    QMap<QString, QSet<int>> numerot;
    QMap<QString, QMap<int, QList<TositeTieto>>> kaytot;
    for(const QVariant& item : t.tositteet.toList()) {
        const QVariantMap map = item.toMap();
        const TositeTieto tosite = tositeMapista(map);
        const QString sarja = map.value("sarja").toString();
        if( !tosite.tunniste) {
            QJsonObject json{
                {"kuvaus", QObject::tr("%1 on kirjanpidossa ilman tositenumeroa.").arg(tositeKuvaus(tosite))},
                {"korjausehdotus", QObject::tr("Avaa ja tallenna tosite Kitsaksessa, jolloin se saa numeron.")}
            };
            lisaaTosite(json, tosite);
            t.lisaa(VAROITUS, "numerointi", tosite.pvm, json);
            continue;
        }
        numerot[sarja].insert(tosite.tunniste);
        kaytot[sarja][tosite.tunniste].append(tosite);
    }

    // Poistetut tositteet selittävät aukkoja (tila 0; SQLite jättää nollakentän pois)
    QMap<QString, QSet<int>> poistetut;
    if( t.virheet.value("poistetut").isEmpty()) {
        for(const QVariant& item : t.poistetut.toList()) {
            const QVariantMap map = item.toMap();
            if( map.value("tila").toInt() != Tosite::POISTETTU || !map.value("tunniste").toInt())
                continue;
            poistetut[map.value("sarja").toString()].insert(map.value("tunniste").toInt());
        }
    }

    for(auto iter = numerot.constBegin(); iter != numerot.constEnd(); ++iter) {
        const QString& sarja = iter.key();
        const QSet<int>& kaytetyt = iter.value();
        int suurin = 0;
        for(int n : kaytetyt)
            suurin = qMax(suurin, n);

        QJsonArray puuttuvat;
        int puuttuvia = 0;
        int poistettuja = 0;
        for(int n = 1; n <= suurin; n++) {
            if( kaytetyt.contains(n))
                continue;
            puuttuvia++;
            if( poistetut.value(sarja).contains(n))
                poistettuja++;
            if( puuttuvat.size() < PUUTTUVIA_NUMEROITA)
                puuttuvat.append(n);
        }
        const QString sarjaNimi = sarja.isEmpty() ? QObject::tr("(ei sarjaa)") : sarja;
        if( puuttuvia) {
            QString kuvaus = QObject::tr("Tositesarjasta %1 puuttuu %2 numeroa väliltä 1–%3.").arg(sarjaNimi).arg(puuttuvia).arg(suurin);
            if( poistettuja)
                kuvaus += QObject::tr(" Näistä %1 on poistettujen tositteiden numeroita.").arg(poistettuja);
            QJsonObject json{
                {"kuvaus", kuvaus},
                {"sarja", sarja},
                {"puuttuvat", puuttuvat},
                {"puuttuvia", puuttuvia},
                {"poistettuja", poistettuja},
                {"korjausehdotus", QObject::tr("Aukot syntyvät yleensä poistetuista tositteista. Tarkista, ettei tositteita "
                                               "puutu, ja dokumentoi poistot tarvittaessa. Numerointia ei muuteta MCP:llä.")}
            };
            t.lisaa(HUOMIO, "numerointi", QStringLiteral("~") + sarja, json);
        }

        // Sama numero useammalla tositteella
        const QMap<int, QList<TositeTieto>>& sarjanKaytot = kaytot.value(sarja);
        for(auto kayttoIter = sarjanKaytot.constBegin(); kayttoIter != sarjanKaytot.constEnd(); ++kayttoIter) {
            if( kayttoIter.value().size() < 2)
                continue;
            QJsonArray tositteet;
            for(const TositeTieto& tosite : kayttoIter.value())
                tositteet.append(tositeEsimerkki(tosite));
            const TositeTieto& eka = kayttoIter.value().first();
            QJsonObject json{
                {"kuvaus", QObject::tr("Tositenumero %1 on käytössä %2 tositteella sarjassa %3.")
                               .arg(eka.tunnus.isEmpty() ? QString::number(kayttoIter.key()) : eka.tunnus)
                               .arg(kayttoIter.value().size()).arg(sarjaNimi)},
                {"sarja", sarja},
                {"tositteet", tositteet},
                {"korjausehdotus", QObject::tr("Selvitä tositteet työkalulla tosite. Numeroinnin korjaus tehdään Kitsaksessa.")}
            };
            lisaaTosite(json, eka);
            t.lisaa(VAROITUS, "numerointi", eka.pvm, json);
        }
    }
}

void tarkastaKeskeneraiset(Tarkastus& t, const QString& tarkastus, const QVariant& vastaus)
{
    if( !t.aloita(tarkastus, {tarkastus}))
        return;

    const QDate paatetty = kp()->tilitpaatetty();
    const QDate tanaan = kp()->paivamaara();
    const bool luonnos = tarkastus == QLatin1String("vanhat_luonnokset");

    for(const QVariant& item : vastaus.toList()) {
        const QVariantMap map = item.toMap();
        const int tila = map.value("tila").toInt();
        // Pilvi ei välttämättä suodata luonnos/saapuneet-parametrilla, joten tila tarkistetaan itse:
        // kirjatut ja poistetut ohitetaan, luonnokset ovat LUONNOS..<KIRJANPIDOSSA,
        // saapuneet SAAPUNUT..<LUONNOS (hylätyt ohitetaan).
        if( tila <= Tosite::POISTETTU || tila >= Tosite::KIRJANPIDOSSA)
            continue;
        if( luonnos ? tila < Tosite::LUONNOS : (tila < Tosite::SAAPUNUT || tila >= Tosite::LUONNOS))
            continue;
        const TositeTieto tosite = tositeMapista(map);
        const QDate pvm = paiva(map.value("pvm"));
        const bool lukittu = pvm.isValid() && paatetty.isValid() && pvm <= paatetty;
        const qint64 ika = pvm.isValid() ? pvm.daysTo(tanaan) : 0;

        QString kuvaus = luonnos
            ? QObject::tr("Luonnos id %1 (%2, %3) on kirjaamatta").arg(tosite.id).arg(tyypinNimi(tosite.tyyppi), map.value("otsikko").toString())
            : QObject::tr("Saapunut tosite id %1 (%2, tila %3) on kirjaamatta").arg(tosite.id)
                  .arg(map.value("otsikko").toString(), Tosite::tilateksti(tila));
        if( pvm.isValid())
            kuvaus += QObject::tr(", päivätty %1 (%2 päivää sitten)").arg(pvm.toString(Qt::ISODate)).arg(ika);
        kuvaus += lukittu ? QObject::tr(". Päivä on lukitulla kaudella, joten tositetta ei voi kirjata tälle päivälle.")
                          : QStringLiteral(".");

        QJsonObject json{
            {"kuvaus", kuvaus},
            {"tosite_id", tosite.id},
            {"tila", tila},
            {"tila_nimi", Tosite::tilateksti(tila)},
            {"otsikko", map.value("otsikko").toString()},
            {"summa", euroa(sentit(map.value("summa")))},
            {"korjausehdotus", luonnos
                 ? QObject::tr("Viimeistele ja kirjaa luonnos Kitsaksessa tai poista se, jos se on tarpeeton.")
                 : QObject::tr("Käsittele saapunut tosite Kitsaksessa (tarkasta, hyväksy ja kirjaa) tai hylkää se.")}
        };
        if( pvm.isValid()) {
            json.insert("pvm", pvm.toString(Qt::ISODate));
            json.insert("ika_paivia", static_cast<int>(ika));
        }
        t.lisaa(lukittu ? VAROITUS : HUOMIO, tarkastus, tosite.pvm, json);
    }
}

void tarkastaErittely(Tarkastus& t)
{
    if( !t.aloita("erittelemattomat", {"erittely"}))
        return;

    const QVariantMap map = t.erittely.toMap();
    for(auto iter = map.constBegin(); iter != map.constEnd(); ++iter) {
        const QString& avain = iter.key();
        if( avain.isEmpty())
            continue;
        const QChar laji = avain.at(avain.length() - 1);

        if( laji == QChar('X')) {
            // Tiliöimättömät viennit (pilvi)
            if( !t.valittu("tuntematon_tili") || t.tilitonVientiLoytyi)
                continue;
            const QVariantMap x = iter.value().toMap();
            const qlonglong summa = sentit(x.value("eur"));
            const int maara = static_cast<int>(x.value("viennit").toList().size());
            t.lisaa(VIRHE, "tuntematon_tili", QString(), QJsonObject{
                {"kuvaus", QObject::tr("Kirjanpidossa on %1 tiliöimätöntä vientiä (yhteensä %2).").arg(maara).arg(euroTeksti(summa))},
                {"summa", euroa(summa)},
                {"vienteja", maara},
                {"korjausehdotus", QObject::tr("Etsi viennit tase-erittelyraportista ja aseta niille tili työkalulla tosite_korjaa.")}
            });
            continue;
        }

        const int tilinumero = avain.left(avain.length() - 1).toInt();
        qlonglong erittelematon = 0;
        bool loytyi = false;
        if( laji == QChar('T')) {
            for(const QVariant& eraArvo : iter.value().toList()) {
                const QVariantMap era = eraArvo.toMap();
                if( era.value("era").toMap().isEmpty()) {
                    erittelematon += sentit(era.value("saldo"));
                    loytyi = true;
                }
            }
        } else if( laji == QChar('E')) {
            for(const QVariant& eraArvo : iter.value().toList()) {
                const QVariantMap era = eraArvo.toMap();
                if( !era.contains("id")) {
                    erittelematon += sentit(era.value("eur"));
                    loytyi = true;
                }
            }
        } else {
            continue;
        }
        if( !loytyi || erittelematon == 0)
            continue;

        t.lisaa(VAROITUS, "erittelemattomat", QString::number(tilinumero), QJsonObject{
            {"kuvaus", QObject::tr("Tasetilillä %1 %2 on erittelemätöntä saldoa %3 tilikauden lopussa, vaikka tili "
                                   "eritellään tase-erittäin.")
                           .arg(tilinumero).arg(McpApu::tilinNimi(tilinumero), euroTeksti(erittelematon))},
            {"tili", tiliJson(tilinumero)},
            {"summa", euroa(erittelematon)},
            {"pvm", t.kausi.paattyy().toString(Qt::ISODate)},
            {"korjausehdotus", QObject::tr("Selvitä avoimet erät ja erittelemättömät viennit työkalulla tase_erat (tili %1) "
                                           "ja kohdista viennit oikeille erille työkalulla erat_kohdista.").arg(tilinumero)}
        });
    }
}

// ---------------------------------------------------------------------------
// Tuloksen muodostus
// ---------------------------------------------------------------------------

void viimeistele(TarkastusPtr t)
{
    lisaaEpatasapainot(*t);

    std::stable_sort(t->loydokset.begin(), t->loydokset.end(), [](const Loydos& a, const Loydos& b) {
        if( a.vakavuus != b.vakavuus)
            return a.vakavuus < b.vakavuus;
        if( a.tyyppiIndeksi != b.tyyppiIndeksi)
            return a.tyyppiIndeksi < b.tyyppiIndeksi;
        return a.jarjestys < b.jarjestys;
    });

    QJsonArray kaikki;
    for(const Loydos& loydos : std::as_const(t->loydokset))
        kaikki.append(loydos.json);

    QJsonObject tyypeittain;
    for(auto iter = t->maarat.constBegin(); iter != t->maarat.constEnd(); ++iter)
        tyypeittain.insert(iter.key(), iter.value());

    QJsonObject yhteenveto{
        {"virheita", t->tasoMaarat[VIRHE]},
        {"varoituksia", t->tasoMaarat[VAROITUS]},
        {"huomioita", t->tasoMaarat[HUOMIO]},
        {"tyypeittain", tyypeittain}
    };
    if( !t->katkaistut.isEmpty()) {
        QJsonObject katkaistut;
        for(auto iter = t->katkaistut.constBegin(); iter != t->katkaistut.constEnd(); ++iter)
            katkaistut.insert(iter.key(), iter.value());
        yhteenveto.insert("katkaistut", katkaistut);
        t->huomautukset.append(QObject::tr("Kustakin tarkastuksesta listataan enintään %1 löydöstä; katkaistut kertoo "
                                           "listaamatta jääneet. Aja tarkastus rajatummin parametrilla tarkastukset.")
                                   .arg(LOYDOKSIA_TYYPPIA_KOHDEN));
    }
    QJsonObject tarkastettu;
    if( t->viennitHaettu)
        tarkastettu.insert("vienteja", t->vientienMaara);
    if( t->tositteet.isValid())
        tarkastettu.insert("tositteita", static_cast<int>(t->tositteet.toList().size()));
    if( !tarkastettu.isEmpty())
        yhteenveto.insert("tarkastettu", tarkastettu);

    if( McpApu::lukittu(t->kausi))
        t->huomautukset.append(QObject::tr("Tilikausi on lukittu (tilit päätetty). Lukitun kauden tositteita ei voi muuttaa; "
                                           "korjaukset kirjataan avoimelle kaudelle työkalulla korjaustosite_luo."));

    QJsonArray ajetut;
    for(const QString& nimi : kaikkiTarkastukset())
        if( t->ajetut.contains(nimi))
            ajetut.append(nimi);

    QJsonObject tulos{
        {"tilikausi", McpApu::tilikausiJson(t->kausi)},
        {"alv_velvollinen", t->alvVelvollinen},
        {"ajetut", ajetut},
        {"ohitetut", t->ohitetut},
        {"yhteenveto", yhteenveto},
        {"loydokset", McpApu::sivuta(kaikki, t->siirtyma, t->raja)},
        {"kesto_ms", static_cast<double>(t->kello->elapsed())}
    };
    if( !t->huomautukset.isEmpty())
        tulos.insert("huomautukset", t->huomautukset);

    McpValmis valmis = t->valmis;
    t->valmis = nullptr;
    if( valmis)
        valmis(McpTulos::ok(tulos));
}

/** Vahvistaa epätasapainoiset tositteet hakemalla ne kokonaisina */
void vahvistaEpatasapainot(TarkastusPtr t)
{
    const int maara = qMin(static_cast<int>(t->epatasapainot.size()), VAHVISTETTAVIA_ENINTAAN);
    if( maara == 0 || !t->tositeOikeus || t->kello->elapsed() > VAHVISTUS_ALOITETTAVA_MS) {
        if( maara > 0)
            t->huomautukset.append(QObject::tr("Epätasapainoisia tositteita ei vahvistettu hakemalla koko tosite "
                                               "(aikaraja tai puuttuva tositteiden selausoikeus)."));
        viimeistele(t);
        return;
    }
    if( t->epatasapainot.size() > maara)
        t->huomautukset.append(QObject::tr("Epätasapainoisista tositteista vahvistettiin %1 suurinta; loput perustuvat "
                                           "tilikauden vientien summiin.").arg(maara));

    auto jono = std::make_shared<Jono>();
    jono->kello = t->kello;
    jono->takaraja = VAHVISTUS_ALOITETTAVA_MS;
    for(int i = 0; i < maara; i++) {
        const int id = t->epatasapainot.at(i).tosite.id;
        Jono::Kysely kysely;
        kysely.polku = QStringLiteral("/tositteet/%1").arg(id);
        kysely.ok = [t, i](const QVariant& vastaus) {
            const QVariantMap map = vastaus.toMap();
            Epatasapaino& s = t->epatasapainot[i];
            if( map.isEmpty() || !map.contains("viennit")) {
                s.vahvistusEpaonnistui = true;
                return;
            }
            qlonglong debet = 0;
            qlonglong kredit = 0;
            for(const QVariant& item : map.value("viennit").toList()) {
                const QVariantMap vienti = item.toMap();
                debet += sentit(vienti.value("debet"));
                kredit += sentit(vienti.value("kredit"));
            }
            s.debet = debet;
            s.kredit = kredit;
            s.vahvistettu = true;
        };
        kysely.virhe = [t, i](const QString&) {
            t->epatasapainot[i].vahvistusEpaonnistui = true;
        };
        jono->odottavat.append(kysely);
    }
    jono->valmis = [t] { viimeistele(t); };
    ajaJono(jono);
}

void analysoi(TarkastusPtr t)
{
    // Viennit: kaikki kuukaudet epäonnistuivat -> viennit-tarkastukset ohitetaan
    if( t->vientiKuukausia > 0) {
        if( t->puuttuvatKuukaudet.size() >= t->vientiKuukausia) {
            if( t->vientiVirhe.isEmpty())
                t->vientiVirhe = QObject::tr("Vientejä ei saatu haettua.");
            t->viennitHaettu = false;
        } else {
            t->vientiVirhe.clear();
            t->viennitHaettu = true;
            if( !t->puuttuvatKuukaudet.isEmpty())
                t->huomautukset.append(QObject::tr("Viennit jäivät hakematta kuukausilta %1; vientien tarkastukset ovat osittaisia.")
                                           .arg(t->puuttuvatKuukaudet.join(QStringLiteral(", "))));
        }
    }

    tarkastaViennit(*t);
    tarkastaTase(*t);
    tarkastaEtumerkit(*t);
    tarkastaLiitteet(*t);
    tarkastaErittely(*t);
    tarkastaKeskeneraiset(*t, QStringLiteral("vanhat_luonnokset"), t->luonnokset);
    tarkastaKeskeneraiset(*t, QStringLiteral("saapuneet"), t->saapuneet);
    tarkastaNumerointi(*t);

    // Vapautetaan vientidata ennen vahvistusvaihetta
    t->vientienMaara = static_cast<int>(t->viennit.size());
    t->viennit = QVariantList();

    vahvistaEpatasapainot(t);
}

// ---------------------------------------------------------------------------
// tarkasta_kirjanpito
// ---------------------------------------------------------------------------

class TarkastaKirjanpitoTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tarkasta_kirjanpito"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Tarkastaa tilikauden kirjanpidon yleisimpien virheiden varalta (vain luku, ei muuta mitään). "
            "Tarkastukset: tase_tasmaa (vastaavaa = vastattavaa, suorat kirjaukset tilikauden tulos -tilille), "
            "epatasapaino (tositteet, joiden debet ≠ kredit), tuntematon_tili (viennit tileille, joita ei ole tilikartassa), "
            "passiivinen_tili (viennit piilotetuille tileille), poikkeava_etumerkki (esim. pankkitili miinuksella, velka "
            "debet-saldolla, kulutili kredit-saldolla), tuplakirjaus (sama pvm, tili, summa ja kumppani usealla tositteella), "
            "liitteeton (kulu-, tulo-, lasku-, tiliote- ja palkkatositteet ilman liitettä), erittelemattomat "
            "(tase-erittäin eriteltävät tilit, joilla on erittelemätöntä saldoa), alv (ALV-koodi ristiriidassa tilin kanssa, "
            "puuttuva ALV-koodi tai ALV-tilin vienti ilman koodia; vain ALV-velvollisille), vanhat_luonnokset, saapuneet "
            "(kirjaamattomat luonnokset ja saapuneet tositteet) ja numerointi (aukot ja päällekkäisyydet tositenumeroissa). "
            "Palauttaa yhteenvedon määrineen sekä sivutetun löydöslistan {vakavuus: virhe|varoitus|huomio, tyyppi, kuvaus, "
            "tosite_id, tunniste, tositetunnus, pvm, tili, summa (euroa), korjausehdotus, ...} vakavimmat ensin. "
            "Korjausehdotukset viittaavat työkaluihin tosite_korjaa, korjaustosite_luo, tase_erat ja erat_kohdista; "
            "kaikki korjaukset vaativat käyttäjän vahvistuksen. Suurella kaudella tarkastus voi kestää kymmeniä sekunteja; "
            "rajaa tarvittaessa parametrilla tarkastukset.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type":"object",
            "properties":{
                "tilikausi":{"type":"string","description":"Tarkastettava tilikausi: tilikauden alkupäivä tai mikä tahansa kauden päivä (VVVV-KK-PP) tai vuosi (VVVV). Oletus: nykyinen tilikausi."},
                "tarkastukset":{"type":"array","items":{"type":"string","enum":["tase_tasmaa","epatasapaino","tuntematon_tili","passiivinen_tili","poikkeava_etumerkki","tuplakirjaus","liitteeton","erittelemattomat","alv","vanhat_luonnokset","saapuneet","numerointi"]},"description":"Ajettavat tarkastukset. Oletus: kaikki."},
                "vakavuus":{"type":"string","enum":["virhe","varoitus","huomio"],"default":"huomio","description":"Vähimmäisvakavuus: virhe = vain virheet, varoitus = virheet ja varoitukset, huomio = kaikki (oletus)."},
                "raja":{"type":"integer","minimum":1,"maximum":500,"default":100,"description":"Palautettavien löydösten enimmäismäärä (oletus 100, enintään 500)."},
                "siirtyma":{"type":"integer","minimum":0,"default":0,"description":"Montako löydöstä ohitetaan alusta (sivutus)."}
            },
            "additionalProperties":false
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::RAPORTIT; }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        if( !kp() || !kp()->yhteysModel()) {
            valmis(McpTulos::epaonnistui(QObject::tr("Kitsaksessa ei ole avattu kirjanpitoa. Avaa kirjanpito Kitsaksessa ja yritä uudelleen.")));
            return;
        }

        auto t = std::make_shared<Tarkastus>();
        t->kello = std::make_shared<QElapsedTimer>();
        t->kello->start();

        QString virhe;
        if( !McpApu::tilikausi(parametrit, QStringLiteral("tilikausi"), t->kausi, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }

        // Tarkastusten valinta
        if( annettu(parametrit, "tarkastukset")) {
            QStringList pyydetyt;
            const QJsonValue arvo = parametrit.value("tarkastukset");
            if( arvo.isArray()) {
                for(const QJsonValue& v : arvo.toArray())
                    pyydetyt.append(v.toString().trimmed().toLower());
            } else if( arvo.isString()) {
                for(const QString& s : arvo.toString().split(QChar(','), Qt::SkipEmptyParts))
                    pyydetyt.append(s.trimmed().toLower());
            } else {
                valmis(McpTulos::epaonnistui(QObject::tr("Parametrin tarkastukset pitää olla lista tarkastusten nimiä.")));
                return;
            }
            for(const QString& nimi : std::as_const(pyydetyt)) {
                if( !kaikkiTarkastukset().contains(nimi)) {
                    valmis(McpTulos::epaonnistui(QObject::tr("Tuntematon tarkastus '%1'. Sallitut: %2.")
                                                     .arg(nimi, kaikkiTarkastukset().join(QStringLiteral(", ")))));
                    return;
                }
                if( !t->valitut.contains(nimi))
                    t->valitut.append(nimi);
            }
        }
        if( t->valitut.isEmpty())
            t->valitut = kaikkiTarkastukset();

        // Vakavuus
        if( annettu(parametrit, "vakavuus")) {
            const QString vakavuus = parametrit.value("vakavuus").toString().trimmed().toLower();
            if( vakavuus == QLatin1String("virhe"))
                t->vahimmaisTaso = VIRHE;
            else if( vakavuus == QLatin1String("varoitus"))
                t->vahimmaisTaso = VAROITUS;
            else if( vakavuus == QLatin1String("huomio"))
                t->vahimmaisTaso = HUOMIO;
            else {
                valmis(McpTulos::epaonnistui(QObject::tr("Tuntematon vakavuus '%1'. Sallitut: virhe, varoitus, huomio.").arg(vakavuus)));
                return;
            }
        }

        t->raja = qMax(1, McpApu::luku(parametrit, "raja", 100, 500));
        t->siirtyma = McpApu::luku(parametrit, "siirtyma", 0);
        t->valmis = valmis;
        t->alvVelvollinen = kp()->asetukset()->onko(AsetusModel::AlvVelvollinen);
        t->tositeOikeus = kp()->yhteysModel()->onkoOikeutta(YhteysModel::TOSITE_SELAUS);

        if( !t->alvVelvollinen)
            t->ohita("alv", QObject::tr("Kirjanpito ei ole ALV-velvollinen."));
        if( !t->tositeOikeus) {
            const QString syy = QObject::tr("Käyttäjällä ei ole tositteiden selausoikeutta.");
            for(const QString& nimi : {QStringLiteral("liitteeton"), QStringLiteral("numerointi"),
                                       QStringLiteral("vanhat_luonnokset"), QStringLiteral("saapuneet")})
                t->ohita(nimi, syy);
        }

        kaynnista(t);
    }

private:
    static void kaynnista(TarkastusPtr t)
    {
        const QString alkaa = t->kausi.alkaa().toString(Qt::ISODate);
        const QString loppuu = t->kausi.paattyy().toString(Qt::ISODate);

        auto jono = std::make_shared<Jono>();
        jono->kello = t->kello;
        jono->takaraja = KYSELYT_ALOITETTAVA_MS;

        auto lisaa = [jono, t](const QString& nimi, const QString& polku, const McpKutsu::Attribuutit& attribuutit,
                               std::function<void(const QVariant&)> tallenna) {
            Jono::Kysely kysely;
            kysely.polku = polku;
            kysely.attribuutit = attribuutit;
            kysely.ok = tallenna;
            kysely.virhe = [t, nimi](const QString& virhe) { t->virheet.insert(nimi, virhe); };
            jono->odottavat.append(kysely);
        };

        const bool viennit = t->valittu("epatasapaino") || t->valittu("tuntematon_tili") ||
                             t->valittu("passiivinen_tili") || t->valittu("tuplakirjaus") || t->valittu("alv");
        const bool tase = t->valittu("tase_tasmaa") || t->valittu("poikkeava_etumerkki");
        const bool tositteet = t->valittu("liitteeton") || t->valittu("numerointi");

        // Hitaimmat ensin, jotta ne alkavat heti
        if( t->valittu("erittelemattomat"))
            lisaa("erittely", "/erat/erittely", {{"alkaa", alkaa}, {"loppuu", loppuu}},
                  [t](const QVariant& v) { t->erittely = v; });
        if( tase) {
            lisaa("tase", "/saldot", {{"pvm", loppuu}, {"tase", QString()}},
                  [t](const QVariant& v) { t->tase = v; });
            lisaa("tulos", "/saldot", {{"pvm", loppuu}, {"alkupvm", alkaa}, {"tuloslaskelma", QString()}},
                  [t](const QVariant& v) { t->tulos = v; });
        }
        if( tositteet)
            lisaa("tositteet", "/tositteet", {{"alkupvm", alkaa}, {"loppupvm", loppuu}},
                  [t](const QVariant& v) { t->tositteet = v; });
        if( t->valittu("numerointi"))
            lisaa("poistetut", "/tositteet", {{"alkupvm", alkaa}, {"loppupvm", loppuu}, {"poistetut", QString()}},
                  [t](const QVariant& v) { t->poistetut = v; });
        if( t->valittu("vanhat_luonnokset"))
            lisaa("vanhat_luonnokset", "/tositteet", {{"loppupvm", loppuu}, {"luonnos", QString()}},
                  [t](const QVariant& v) { t->luonnokset = v; });
        if( t->valittu("saapuneet"))
            lisaa("saapuneet", "/tositteet", {{"loppupvm", loppuu}, {"saapuneet", QString()}},
                  [t](const QVariant& v) { t->saapuneet = v; });

        // Viennit kuukausittain
        if( viennit) {
            QDate alku = t->kausi.alkaa();
            const QDate loppu = t->kausi.paattyy();
            while( alku.isValid() && alku <= loppu) {
                QDate kuunLoppu(alku.year(), alku.month(), alku.daysInMonth());
                if( kuunLoppu > loppu)
                    kuunLoppu = loppu;
                const QString kuukausi = alku.toString(QStringLiteral("yyyy-MM"));
                t->vientiKuukausia++;

                Jono::Kysely kysely;
                kysely.polku = QStringLiteral("/viennit");
                kysely.attribuutit = {{"alkupvm", alku.toString(Qt::ISODate)}, {"loppupvm", kuunLoppu.toString(Qt::ISODate)}};
                kysely.ok = [t](const QVariant& v) { t->viennit.append(v.toList()); };
                kysely.virhe = [t, kuukausi](const QString& virhe) {
                    t->puuttuvatKuukaudet.append(kuukausi);
                    if( t->vientiVirhe.isEmpty())
                        t->vientiVirhe = virhe;
                };
                jono->odottavat.append(kysely);
                alku = kuunLoppu.addDays(1);
            }
        }

        jono->valmis = [t] {
            // Kaikki kyselyt epäonnistuivat -> palautetaan virhe
            const int kyselyja = static_cast<int>(t->virheet.size()) + t->vientiKuukausia;
            const bool vientejaSaatiin = t->vientiKuukausia > t->puuttuvatKuukaudet.size();
            bool muitaSaatiin = false;
            for(const QVariant* v : {&t->tase, &t->tulos, &t->tositteet, &t->poistetut, &t->luonnokset,
                                     &t->saapuneet, &t->erittely}) {
                if( v->isValid()) {
                    muitaSaatiin = true;
                    break;
                }
            }
            if( kyselyja > 0 && !vientejaSaatiin && !muitaSaatiin) {
                QString virhe = t->vientiVirhe;
                if( virhe.isEmpty() && !t->virheet.isEmpty())
                    virhe = t->virheet.first();
                McpValmis valmis = t->valmis;
                t->valmis = nullptr;
                if( valmis)
                    valmis(McpTulos::epaonnistui(QObject::tr("Kirjanpidon tarkastus epäonnistui: %1").arg(virhe)));
                return;
            }
            analysoi(t);
        };
        ajaJono(jono);
    }
};

} // namespace

void rekisteroiTarkastusTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new TarkastaKirjanpitoTyokalu);
}
