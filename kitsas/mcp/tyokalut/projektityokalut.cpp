/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Projektityökalut (kohdennukset: kustannuspaikat, projektit, merkkaukset):
 *   projekti        (luku)       kohdennuksen tiedot, toteuma ja budjetti tileittäin kausittain,
 *                                erotus sekä kohdennukselle kirjatut viennit sivutettuna
 *   kohdennus_luo   (kirjoittava) uusi kohdennus tai olemassa olevan muokkaus
 *   kohdenna        (kirjoittava) vientien kohdennus/merkkaukset, tositteittain yhden vahvistuksen jälkeen
 *
 * Reitit (ks. sqlite/routes/saldotroute.cpp, budjettiroute.cpp, viennitroute.cpp, kohdennusroute.cpp):
 *   GET  /saldot?alkupvm&pvm&tuloslaskelma&kohdennus=N -> { "tili": kredit − debet }
 *        kustannuspaikka sisältää alaprojektit (Kohdennus.kuuluu), merkkaus Merkkaus-taulusta.
 *   GET  /budjetti/{kauden alku}?kohdennus=N            -> { "tili": euro } (N ja sen alikohdennukset)
 *   GET  /viennit?alkupvm&loppupvm&kohdennus=N          -> [ { id, pvm, tili, debet, kredit, selite, kohdennus,
 *                                                           tosite:{id,pvm,tunniste,sarja,tyyppi}, merkkaukset:[id] } ]
 *        (sama kuin Kitsaksen pääkirja kohdennuksella; projekti = tarkka, kustannuspaikka = myös alaprojektit,
 *        merkkaus = Merkkaus-liitos)
 *   GET  /kohdennukset                                  -> [ { id, tyyppi, nimi:{kieli:teksti}, kuuluu, alkaa, paattyy, lkm, mlkm } ]
 *   POST /kohdennukset, PUT /kohdennukset/{id}          data = Kohdennus::data() (sama kuin KohdennusModel::tallenna)
 *
 * Kohdennusten muokkaus vaatii Kitsaksessa PERUSASETUKSET-oikeuden (maaritys/maarityssivu.cpp:
 * Kohdennukset-sivu kuuluu perusvalintoihin). Vientien kohdennus on tositteen muokkausta (TOSITE_MUOKKAUS).
 *
 * kohdenna tallentaa Kitsaksen omalla Tosite-luokalla (mcp/tositemuokkaus.h). Pelkkä kohdennuksen tai
 * merkkausten muutos ei vaikuta ALV:iin, joten se sallitaan myös ALV-ilmoitetulla kaudella
 * (TositeMuokkaus::salliAlvNeutraaliMuutos); merkkausten muutos sallitaan vain tämän työkalun
 * pyytämänä (TositeMuokkaus::salliKentanMuutos("merkkaukset")).
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"
#include "mcp/mcpvahvistusdialogi.h"
#include "mcp/budjettimuutos.h"
#include "mcp/tositemuokkaus.h"

#include "model/tosite.h"
#include "model/tositevienti.h"
#include "db/kirjanpito.h"
#include "db/tilikausimodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/kohdennusmodel.h"
#include "db/kohdennus.h"
#include "db/yhteysmodel.h"

#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QVariantMap>
#include <QVariantList>
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>

namespace {

// ---------------------------------------------------------------------------
// Vakiot ja apufunktiot
// ---------------------------------------------------------------------------

/** MCP-palvelimen aikaraja työkalulle (mcppalvelin.cpp) */
constexpr qint64 PALVELIMEN_AIKARAJA_MS = 120000;
/** Tämän jälkeen uutta tallennusta ei enää aloiteta */
constexpr qint64 VIIMEINEN_KIRJOITUSHETKI_MS = 105000;
constexpr int MAKS_KOHDISTUKSIA = 100;
constexpr int MAKS_TOSITTEITA = 20;
constexpr int MAKS_KAUSIA = 15;
constexpr int MAKS_NIMEN_PITUUS = 100;

using Ptr = TositeMuokkaus::Ptr;

const char* ETUMERKIT =
    "Etumerkit kuten tuloslaskelmassa ja budjetissa: tulot positiivisina, menot negatiivisina "
    "(kredit − debet). erotus = toteuma − budjetti (positiivinen = tulosta parantava). "
    "Viennin summa = kredit − debet.";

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

/** Kokonaisluku JSON-arvosta (luku tai numeerinen merkkijono) */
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

QString tallennusTeksti()
{
    return kp()->onkoPilvessa() ? QObject::tr("Kitsas-pilvi") : QObject::tr("paikallinen tiedosto");
}

QString pvmTeksti(const QDate& pvm)
{
    return pvm.isValid() ? pvm.toString(QStringLiteral("dd.MM.yyyy")) : QString();
}

QString isoPvm(const QDate& pvm)
{
    return pvm.isValid() ? pvm.toString(Qt::ISODate) : QString();
}

QString tyyppiTeksti(int tyyppi)
{
    switch (tyyppi) {
    case Kohdennus::KUSTANNUSPAIKKA: return QStringLiteral("kustannuspaikka");
    case Kohdennus::PROJEKTI: return QStringLiteral("projekti");
    case Kohdennus::MERKKAUS: return QStringLiteral("merkkaus");
    default: return QStringLiteral("yleinen");
    }
}

bool tulkitseTyyppi(const QString& teksti, int& tyyppi)
{
    const QString t = teksti.trimmed().toLower();
    if( t == QLatin1String("kustannuspaikka")) tyyppi = Kohdennus::KUSTANNUSPAIKKA;
    else if( t == QLatin1String("projekti")) tyyppi = Kohdennus::PROJEKTI;
    else if( t == QLatin1String("merkkaus")) tyyppi = Kohdennus::MERKKAUS;
    else return false;
    return true;
}

/** Onko päivä kohdennuksen voimassaolon sisällä (rajat mukaan lukien; puuttuva raja = rajaton) */
bool voimassa(const Kohdennus& k, const QDate& pvm)
{
    if( !pvm.isValid())
        return true;
    return (!k.alkaa().isValid() || pvm >= k.alkaa()) && (!k.paattyy().isValid() || pvm <= k.paattyy());
}

QString voimassaoloTeksti(const Kohdennus& k)
{
    if( !k.alkaa().isValid() && !k.paattyy().isValid())
        return QObject::tr("toistaiseksi");
    return QStringLiteral("%1 – %2").arg(pvmTeksti(k.alkaa()), pvmTeksti(k.paattyy()));
}

/** Kohdennuksen tiedot JSON:na */
QJsonObject kohdennusJson(const Kohdennus& k)
{
    QJsonObject o{
        {"id", k.id()},
        {"nimi", k.nimi()},
        {"tyyppi", tyyppiTeksti(k.tyyppi())}
    };
    if( k.tyyppi() == Kohdennus::PROJEKTI) {
        o.insert("kuuluu", k.kuuluu());
        if( k.kuuluu())
            o.insert("kuuluu_nimi", McpApu::kohdennuksenNimi(k.kuuluu()));
    }
    if( k.alkaa().isValid()) o.insert("alkaa", isoPvm(k.alkaa()));
    if( k.paattyy().isValid()) o.insert("paattyy", isoPvm(k.paattyy()));
    return o;
}

/** Nimien vertailu: välilyönnit reunoilta pois, kirjainkoko ei merkitse */
bool samaNimi(const QString& a, const QString& b)
{
    return a.trimmed().compare(b.trimmed(), Qt::CaseInsensitive) == 0;
}

/**
 * Kohdennus id:llä (luku / numeerinen merkkijono) tai nimellä Kitsaksen kohdennusmallista.
 * Id 0 = "Yleinen" (ei kohdennusta) palautetaan tyypillä EIKOHDENNETA.
 */
bool etsiKohdennus(const QJsonValue& arvo, Kohdennus& tulos, QString& virhe, const QString& kuka)
{
    int id = -1;
    if( arvo.isDouble()) {
        if( !kokonaisluku(arvo, id) || id < 0) {
            virhe = QObject::tr("%1: kohdennuksen id on virheellinen.").arg(kuka);
            return false;
        }
    } else if( arvo.isString()) {
        bool ok = false;
        const int luku = arvo.toString().trimmed().toInt(&ok);
        if( ok) {
            if( luku < 0) {
                virhe = QObject::tr("%1: kohdennuksen id on virheellinen.").arg(kuka);
                return false;
            }
            id = luku;
        }
    } else {
        virhe = QObject::tr("%1: anna kohdennuksen id (luku) tai nimi.").arg(kuka);
        return false;
    }

    if( id == 0) {
        tulos = Kohdennus();
        return true;
    }
    if( id > 0) {
        const Kohdennus k = kp()->kohdennukset()->kohdennus(id);
        if( k.id() != id) {
            virhe = QObject::tr("%1: kohdennusta id %2 ei ole. Kohdennukset saat työkalulla kohdennukset.").arg(kuka).arg(id);
            return false;
        }
        tulos = k;
        return true;
    }

    const QString nimi = arvo.toString().trimmed();
    if( nimi.isEmpty()) {
        virhe = QObject::tr("%1: kohdennus puuttuu.").arg(kuka);
        return false;
    }
    QList<Kohdennus> osumat;
    for(const Kohdennus& k : kp()->kohdennukset()->kohdennukset()) {
        if( k.id() && (samaNimi(k.nimi(), nimi) || samaNimi(k.kaannos(QStringLiteral("fi")), nimi)))
            osumat.append(k);
    }
    if( osumat.isEmpty()) {
        virhe = QObject::tr("%1: kohdennusta \"%2\" ei löydy. Kohdennukset saat työkalulla kohdennukset.").arg(kuka, nimi);
        return false;
    }
    if( osumat.size() > 1) {
        QStringList idt;
        for(const auto& k : osumat) idt << QString::number(k.id());
        virhe = QObject::tr("%1: nimellä \"%2\" löytyy useita kohdennuksia (id %3). Anna id.").arg(kuka, nimi, idt.join(", "));
        return false;
    }
    tulos = osumat.first();
    return true;
}

/** Tositetunnus /viennit-vastauksen tosite-kartasta */
QString tunnusKartasta(const QVariantMap& tosite, const QDate& varapvm)
{
    const int tunniste = tosite.value("tunniste").toInt();
    if( !tunniste)
        return QString();
    QDate pvm = tosite.value("pvm").toDate();
    if( !pvm.isValid()) pvm = varapvm;
    return kp()->tositeTunnus(tunniste, pvm, tosite.value("sarja").toString());
}

/** Litteä {tili: euro} -vastaus sentteinä, nollat pois */
QMap<int, qlonglong> tilisummat(const QVariant& vastaus)
{
    QMap<int, qlonglong> tulos;
    const QVariantMap map = vastaus.toMap();
    for(auto it = map.constBegin(); it != map.constEnd(); ++it) {
        bool ok = false;
        const int tili = it.key().toInt(&ok);
        if( !ok)
            continue;
        const qlonglong sentit = McpApu::sentteina(it.value());
        if( sentit)
            tulos.insert(tili, sentit);
    }
    return tulos;
}

QString lajiTekstina(const BudjettiMuutos::TiliTieto& tieto)
{
    if( tieto.tulo) return QStringLiteral("tulo");
    if( tieto.meno) return QStringLiteral("meno");
    return QStringLiteral("muu");
}

/** Toteuma ja budjetti summattuina tulo-/meno-/muihin tileihin */
struct Vertailusummat
{
    BudjettiMuutos::Summat toteuma;
    BudjettiMuutos::Summat budjetti;

    void lisaa(const BudjettiMuutos::TiliTieto& tieto, qlonglong t, qlonglong b)
    {
        if( tieto.tulo) { toteuma.tulot += t; budjetti.tulot += b; }
        else if( tieto.meno) { toteuma.menot += t; budjetti.menot += b; }
        else { toteuma.muut += t; budjetti.muut += b; }
    }
};

QJsonObject vertailuRivi(qlonglong toteuma, qlonglong budjetti, bool budjettiMukana)
{
    QJsonObject o{ {"toteuma", McpApu::sentitEuroiksi(toteuma)} };
    if( budjettiMukana) {
        o.insert("budjetti", McpApu::sentitEuroiksi(budjetti));
        o.insert("erotus", McpApu::sentitEuroiksi(toteuma - budjetti));
    }
    return o;
}

QJsonObject summatJson(const Vertailusummat& s, bool budjettiMukana)
{
    QJsonObject o{
        {"tulot", vertailuRivi(s.toteuma.tulot, s.budjetti.tulot, budjettiMukana)},
        {"menot", vertailuRivi(s.toteuma.menot, s.budjetti.menot, budjettiMukana)},
        {"tulos", vertailuRivi(s.toteuma.tulos(), s.budjetti.tulos(), budjettiMukana)}
    };
    if( s.toteuma.muut || s.budjetti.muut)
        o.insert("muut", vertailuRivi(s.toteuma.muut, s.budjetti.muut, budjettiMukana));
    return o;
}

/** Tilirivit (toteuma, budjetti, erotus) tileittäin; lisää summiin */
QJsonArray tiliRivit(const QMap<int, qlonglong>& toteuma, const QMap<int, qlonglong>& budjetti, bool budjettiMukana,
                     const BudjettiMuutos::TiliHaku& tilit, Vertailusummat& summat)
{
    QMap<int, bool> kaikki;
    for(auto it = toteuma.constBegin(); it != toteuma.constEnd(); ++it) kaikki.insert(it.key(), true);
    for(auto it = budjetti.constBegin(); it != budjetti.constEnd(); ++it) kaikki.insert(it.key(), true);

    QJsonArray rivit;
    for(auto it = kaikki.constBegin(); it != kaikki.constEnd(); ++it) {
        const int tili = it.key();
        const BudjettiMuutos::TiliTieto tieto = tilit(tili);
        const qlonglong t = toteuma.value(tili, 0);
        const qlonglong b = budjettiMukana ? budjetti.value(tili, 0) : 0;
        QJsonObject rivi = vertailuRivi(t, b, budjettiMukana);
        rivi.insert("tili", tili);
        rivi.insert("nimi", tieto.nimi);
        rivi.insert("laji", lajiTekstina(tieto));
        rivit.append(rivi);
        summat.lisaa(tieto, t, b);
    }
    return rivit;
}

// ---------------------------------------------------------------------------
// Rinnakkaiset haut, joissa osa saa epäonnistua (esim. budjetti ilman oikeutta)
// ---------------------------------------------------------------------------

struct Keruu
{
    QList<QVariant> tulokset;
    QStringList virheet;
    int jaljella = 0;
    std::function<void(const Keruu&)> valmis;
};
using KeruuPtr = std::shared_ptr<Keruu>;

struct Haku
{
    QString polku;
    McpKutsu::Attribuutit attribuutit;
};

void haeKaikki(const QList<Haku>& haut, std::function<void(const Keruu&)> valmis)
{
    KeruuPtr k = std::make_shared<Keruu>();
    k->jaljella = static_cast<int>(haut.size());
    for(int i = 0; i < haut.size(); i++) {
        k->tulokset.append(QVariant());
        k->virheet.append(QString());
    }
    k->valmis = valmis;
    if( haut.isEmpty()) {
        valmis(*k);
        return;
    }
    auto yksiValmis = [](KeruuPtr kk) {
        if( --kk->jaljella == 0 && kk->valmis) {
            const auto kutsu = kk->valmis;
            kk->valmis = nullptr;
            kutsu(*kk);
        }
    };
    for(int i = 0; i < haut.size(); i++) {
        McpKutsu::hae(haut.at(i).polku, haut.at(i).attribuutit,
            [k, i, yksiValmis](const QVariant& v) { k->tulokset[i] = v; yksiValmis(k); },
            [k, i, yksiValmis](const QString& e) {
                k->virheet[i] = e.isEmpty() ? QObject::tr("tuntematon virhe") : e;
                yksiValmis(k);
            });
    }
}

// ---------------------------------------------------------------------------
// Operaation tila kirjoittaville työkaluille (kirjanpidon vaihdon vahti, aikaraja)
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
    std::shared_ptr<bool> vaihtui = op->vaihtui;
    op->vahti = QObject::connect(kp(), &Kirjanpito::tietokantaVaihtui, kp(), [vaihtui] { *vaihtui = true; });
    return op;
}

/** Vahvistusdialogin aikaraja sekunteina (0 = aikaa ei jäänyt) */
int vahvistuksenAikaraja(const OpPtr& op, int tallennuksia)
{
    const qint64 jaljella = PALVELIMEN_AIKARAJA_MS - op->kello.elapsed();
    const qint64 varaus = 25000 + 3000 * static_cast<qint64>(tallennuksia);
    const qint64 sekunnit = (jaljella - varaus) / 1000;
    if( sekunnit < 15)
        return 0;
    const qint64 yla = McpVahvistusDialogi::OLETUS_AIKARAJA_S;
    return static_cast<int>(std::min<qint64>(sekunnit, yla));
}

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

QString kuivaharjoitusOhje(const QString& tyokalu)
{
    return QObject::tr("Mitään ei tallennettu. Näytä muutokset ja varoitukset käyttäjälle. Tallenna kutsumalla %1 uudelleen "
                       "TÄSMÄLLEEN samoilla parametreilla ja kuivaharjoitus=false; Kitsas pyytää silloin käyttäjältä vahvistuksen "
                       "omassa ikkunassaan (vastattava noin 90 sekunnin kuluessa).").arg(tyokalu);
}

const char* HYLATTY =
    "Käyttäjä hylkäsi muutoksen Kitsaksessa (tai vahvistuksen aikaraja umpeutui). "
    "Mitään ei tallennettu. Älä yritä uudelleen kysymättä käyttäjältä.";

// ===========================================================================
// projekti
// ===========================================================================

struct Jakso
{
    Tilikausi kausi;
    QDate alku;
    QDate loppu;
};

class ProjektiTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("projekti"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Projektin tai muun kohdennuksen (kustannuspaikka, projekti, merkkaus) seuranta: tiedot (tyyppi, kuuluu, "
            "voimassaolo), toteuma tileittäin tilikausittain, saman kauden budjetti ja erotus, sekä kohdennukselle "
            "kirjatut viennit sivutettuna (tositetunnus, pvm, tili, selite, summa, vienti_id). "
            "Kauden valinta: tilikausi (oletus nykyinen), tai alkupvm/loppupvm, tai kaikki_kaudet=true (kaikki "
            "tilikaudet, jotka osuvat kohdennuksen voimassaoloon; ilman voimassaoloa kaikki kaudet). Usealle kaudelle "
            "ulottuvasta projektista palautetaan kausikohtaiset luvut ja yhteensa. Budjetti on aina koko tilikauden "
            "budjetti (/budjetti); jos oikeus puuttuu, budjetti jätetään pois. Kustannuspaikan luvut sisältävät sen "
            "projektit. Etumerkit: tulot +, menot − (kredit − debet). Viennit, joiden päivä on voimassaolon "
            "ulkopuolella, merkitään. Kohdennuksen vienti_id:t kelpaavat työkalulle kohdenna.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "kohdennus": {"type": ["integer", "string"], "description": "Kohdennuksen id tai nimi (ks. kohdennukset)."},
                "tilikausi": {"type": "string", "description": "Tilikauden alkupäivä VVVV-KK-PP, mikä tahansa kauden päivä tai vuosi VVVV. Oletus: nykyinen tilikausi."},
                "alkupvm": {"type": "string", "description": "Valinnainen jakson alku VVVV-KK-PP (korvaa tilikauden alun)."},
                "loppupvm": {"type": "string", "description": "Valinnainen jakson loppu VVVV-KK-PP (korvaa tilikauden lopun)."},
                "kaikki_kaudet": {"type": "boolean", "default": false, "description": "true = kaikki voimassaoloon osuvat tilikaudet kokonaisina."},
                "viennit": {"type": "boolean", "default": true, "description": "false = jätä vientilista pois."},
                "raja": {"type": "integer", "default": 100, "description": "Vientejä enintään (max 500)."},
                "siirtyma": {"type": "integer", "default": 0, "description": "Sivutuksen alku vientilistassa."}
            },
            "required": ["kohdennus"]
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::RAPORTIT; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        McpValmis valmis = kerran(valmisFunktio);
        if( !kirjanpitoAuki()) { valmis(McpTulos::epaonnistui(eiKirjanpitoa())); return; }

        QString virhe;
        if( !annettu(parametrit, "kohdennus")) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametri kohdennus puuttuu (id tai nimi)."))); return;
        }
        Kohdennus k;
        if( !etsiKohdennus(parametrit.value("kohdennus"), k, virhe, QStringLiteral("kohdennus"))) {
            valmis(McpTulos::epaonnistui(virhe)); return;
        }
        if( k.id() == 0) {
            valmis(McpTulos::epaonnistui(QObject::tr("Kohdennus 0 on \"Yleinen\" (kohdentamaton). Anna kustannuspaikan, projektin tai merkkauksen id."))); return;
        }

        // ---- jakso ----------------------------------------------------------
        const bool kaikki = totuus(parametrit, "kaikki_kaudet", false);
        QDate alkuParam, loppuParam;
        if( annettu(parametrit, "alkupvm")) {
            alkuParam = McpApu::pvm(parametrit, "alkupvm");
            if( !alkuParam.isValid()) { valmis(McpTulos::epaonnistui(QObject::tr("Parametri alkupvm on virheellinen (VVVV-KK-PP)."))); return; }
        }
        if( annettu(parametrit, "loppupvm")) {
            loppuParam = McpApu::pvm(parametrit, "loppupvm");
            if( !loppuParam.isValid()) { valmis(McpTulos::epaonnistui(QObject::tr("Parametri loppupvm on virheellinen (VVVV-KK-PP)."))); return; }
        }

        TilikausiModel* kaudet = kp()->tilikaudet();
        const QDate kpAlkaa = kaudet->kirjanpitoAlkaa();
        const QDate kpLoppuu = kaudet->kirjanpitoLoppuu();
        QDate alku, loppu;
        if( kaikki) {
            alku = k.alkaa().isValid() ? k.alkaa() : kpAlkaa;
            loppu = k.paattyy().isValid() ? k.paattyy() : kpLoppuu;
            if( alku < kpAlkaa) alku = kpAlkaa;
            if( loppu > kpLoppuu) loppu = kpLoppuu;
            // Kaudet kokonaisina, jotta myös voimassaolon ulkopuolelle kirjatut viennit näkyvät
            const Tilikausi ak = kp()->tilikausiPaivalle(alku);
            const Tilikausi lk = kp()->tilikausiPaivalle(loppu);
            if( ak.alkaa().isValid()) alku = ak.alkaa();
            if( lk.paattyy().isValid()) loppu = lk.paattyy();
        } else {
            Tilikausi kausi;
            const bool kausiAnnettu = annettu(parametrit, "tilikausi");
            if( kausiAnnettu || (!alkuParam.isValid() && !loppuParam.isValid())) {
                if( !McpApu::tilikausi(parametrit, "tilikausi", kausi, virhe)) { valmis(McpTulos::epaonnistui(virhe)); return; }
            } else {
                kausi = kp()->tilikausiPaivalle(alkuParam.isValid() ? alkuParam : loppuParam);
            }
            alku = kausi.alkaa();
            loppu = kausi.paattyy();
        }
        if( alkuParam.isValid()) alku = alkuParam;
        if( loppuParam.isValid()) loppu = loppuParam;
        if( alkuParam.isValid() && !loppuParam.isValid() && !kaikki) {
            const Tilikausi lk = kp()->tilikausiPaivalle(alkuParam);
            if( lk.paattyy().isValid() && loppu < alku) loppu = lk.paattyy();
        }
        if( alku.isValid() && alku < kpAlkaa) alku = kpAlkaa;
        if( loppu.isValid() && loppu > kpLoppuu) loppu = kpLoppuu;
        if( !alku.isValid() || !loppu.isValid() || alku > loppu) {
            valmis(McpTulos::epaonnistui(QObject::tr("Jakso on virheellinen tai kirjanpidon ulkopuolella (%1 – %2). Kirjanpito %3 – %4.")
                                             .arg(isoPvm(alku), isoPvm(loppu), isoPvm(kpAlkaa), isoPvm(kpLoppuu))));
            return;
        }

        QList<Jakso> jaksot;
        for(int i = 0; i < kaudet->rowCount(); i++) {
            const Tilikausi kausi = kaudet->tilikausiIndeksilla(i);
            if( !kausi.alkaa().isValid() || kausi.paattyy() < alku || kausi.alkaa() > loppu)
                continue;
            Jakso j;
            j.kausi = kausi;
            j.alku = std::max(alku, kausi.alkaa());
            j.loppu = std::min(loppu, kausi.paattyy());
            jaksot.append(j);
        }
        std::sort(jaksot.begin(), jaksot.end(), [](const Jakso& a, const Jakso& b) { return a.alku < b.alku; });
        if( jaksot.isEmpty()) {
            valmis(McpTulos::epaonnistui(QObject::tr("Jaksolle %1 – %2 ei ole tilikausia.").arg(isoPvm(alku), isoPvm(loppu)))); return;
        }
        if( jaksot.size() > MAKS_KAUSIA) {
            valmis(McpTulos::epaonnistui(QObject::tr("Jakso kattaa %1 tilikautta; enintään %2 kerralla. Rajaa alkupvm/loppupvm.")
                                             .arg(jaksot.size()).arg(MAKS_KAUSIA)));
            return;
        }

        const bool vientiLista = totuus(parametrit, "viennit", true);
        const int raja = McpApu::luku(parametrit, "raja", 100, 500);
        const int siirtyma = McpApu::luku(parametrit, "siirtyma", 0);
        const QString kid = QString::number(k.id());

        // ---- haut: /saldot ja /budjetti kausittain, /viennit koko jaksolta --------
        QList<Haku> haut;
        for(const Jakso& j : jaksot) {
            haut.append(Haku{ QStringLiteral("/saldot"), McpKutsu::Attribuutit{
                {QStringLiteral("alkupvm"), isoPvm(j.alku)},
                {QStringLiteral("pvm"), isoPvm(j.loppu)},
                {QStringLiteral("tuloslaskelma"), QString()},
                {QStringLiteral("kohdennus"), kid} } });
            haut.append(Haku{ QStringLiteral("/budjetti/%1").arg(isoPvm(j.kausi.alkaa())), McpKutsu::Attribuutit{
                {QStringLiteral("kohdennus"), kid} } });
        }
        if( vientiLista) {
            haut.append(Haku{ QStringLiteral("/viennit"), McpKutsu::Attribuutit{
                {QStringLiteral("alkupvm"), isoPvm(jaksot.first().alku)},
                {QStringLiteral("loppupvm"), isoPvm(jaksot.last().loppu)},
                {QStringLiteral("kohdennus"), kid} } });
        }

        haeKaikki(haut, [valmis, k, jaksot, vientiLista, raja, siirtyma](const Keruu& tulos) {
            // Pakolliset: saldot ja viennit
            for(int i = 0; i < jaksot.size(); i++) {
                if( !tulos.virheet.at(2 * i).isEmpty()) {
                    valmis(McpTulos::epaonnistui(QObject::tr("Toteuman haku (/saldot) epäonnistui: %1").arg(tulos.virheet.at(2 * i))));
                    return;
                }
            }
            const int vientiIndeksi = static_cast<int>(2 * jaksot.size());
            if( vientiLista && !tulos.virheet.at(vientiIndeksi).isEmpty()) {
                valmis(McpTulos::epaonnistui(QObject::tr("Vientien haku (/viennit) epäonnistui: %1").arg(tulos.virheet.at(vientiIndeksi))));
                return;
            }

            const BudjettiMuutos::TiliHaku tilit = BudjettiMuutos::kirjanpidonTilit();
            QStringList havainnot;
            QJsonArray kausiLista;
            Vertailusummat kaikkiSummat;
            QMap<int, qlonglong> toteumaYht, budjettiYht;
            bool budjettiKaikilla = true;
            bool budjettiJollain = false;

            for(int i = 0; i < jaksot.size(); i++) {
                const Jakso& j = jaksot.at(i);
                const QMap<int, qlonglong> toteuma = tilisummat(tulos.tulokset.at(2 * i));
                const QString budjettiVirhe = tulos.virheet.at(2 * i + 1);
                const bool budjettiMukana = budjettiVirhe.isEmpty();
                const QMap<int, qlonglong> budjetti = budjettiMukana ? tilisummat(tulos.tulokset.at(2 * i + 1)) : QMap<int, qlonglong>();

                Vertailusummat summat;
                const QJsonArray rivit = tiliRivit(toteuma, budjetti, budjettiMukana, tilit, summat);

                QJsonObject o{
                    {"tilikausi", McpApu::tilikausiJson(j.kausi)},
                    {"toteuma_alkaa", isoPvm(j.alku)},
                    {"toteuma_loppuu", isoPvm(j.loppu)},
                    {"rivit", rivit},
                    {"summat", summatJson(summat, budjettiMukana)}
                };
                if( budjettiMukana) {
                    o.insert("budjetti_on", !budjetti.isEmpty());
                    if( j.alku != j.kausi.alkaa() || j.loppu != j.kausi.paattyy())
                        o.insert("huomautus", QObject::tr("Toteuma on osajaksolta, budjetti koko tilikaudelta."));
                    budjettiJollain = budjettiJollain || !budjetti.isEmpty();
                } else {
                    o.insert("budjetti_virhe", budjettiVirhe);
                    budjettiKaikilla = false;
                }
                kausiLista.append(o);

                for(auto it = toteuma.constBegin(); it != toteuma.constEnd(); ++it) toteumaYht[it.key()] += it.value();
                for(auto it = budjetti.constBegin(); it != budjetti.constEnd(); ++it) budjettiYht[it.key()] += it.value();
            }

            QJsonObject vastaus{
                {"kohdennus", kohdennusJson(k)},
                {"jakso", QJsonObject{ {"alkaa", isoPvm(jaksot.first().alku)}, {"loppuu", isoPvm(jaksot.last().loppu)} }},
                {"etumerkit", QString::fromUtf8(ETUMERKIT)},
                {"kaudet", kausiLista}
            };
            if( k.tyyppi() == Kohdennus::KUSTANNUSPAIKKA) {
                QJsonArray alat;
                for(const Kohdennus& p : kp()->kohdennukset()->kohdennukset())
                    if( p.tyyppi() == Kohdennus::PROJEKTI && p.kuuluu() == k.id())
                        alat.append(QJsonObject{ {"id", p.id()}, {"nimi", p.nimi()} });
                vastaus.insert("projektit", alat);
                if( !alat.isEmpty())
                    havainnot << QObject::tr("Kustannuspaikan luvut ja viennit sisältävät myös sen %1 projektia.").arg(alat.size());
            }
            if( jaksot.size() > 1) {
                Vertailusummat yht;
                const QJsonArray rivit = tiliRivit(toteumaYht, budjettiYht, budjettiKaikilla, tilit, yht);
                vastaus.insert("yhteensa", QJsonObject{ {"rivit", rivit}, {"summat", summatJson(yht, budjettiKaikilla)} });
            }
            if( !budjettiKaikilla)
                havainnot << QObject::tr("Budjettia ei saatu kaikilta kausilta (oikeus tai yhteys puuttuu); budjetti ja erotus puuttuvat niiltä.");
            else if( !budjettiJollain)
                havainnot << QObject::tr("Kohdennukselle ei ole budjettia valituilla kausilla.");

            // ---- viennit ----------------------------------------------------
            if( vientiLista) {
                QJsonArray kaikkiViennit;
                qlonglong debetYht = 0, kreditYht = 0;
                int ulkopuolella = 0;
                for(const auto& item : tulos.tulokset.at(vientiIndeksi).toList()) {
                    const QVariantMap v = item.toMap();
                    const QDate pvm = v.value("pvm").toDate();
                    const QVariant tositeArvo = v.value("tosite");
                    QVariantMap tosite;
                    int tositeId = 0;
                    if( tositeArvo.typeId() == QMetaType::QVariantMap) {
                        tosite = tositeArvo.toMap();
                        tositeId = tosite.value("id").toInt();
                    } else {
                        tositeId = tositeArvo.toInt();
                    }
                    const qlonglong debet = McpApu::sentteina(v.value("debet"));
                    const qlonglong kredit = McpApu::sentteina(v.value("kredit"));
                    debetYht += debet;
                    kreditYht += kredit;
                    const int tili = v.value("tili").toInt();

                    QJsonObject r{
                        {"vienti_id", v.value("id").toInt()},
                        {"tosite_id", tositeId},
                        {"tositetunnus", tunnusKartasta(tosite, pvm)},
                        {"pvm", isoPvm(pvm)},
                        {"tili", tili},
                        {"tili_nimi", McpApu::tilinNimi(tili)},
                        {"selite", v.value("selite").toString()},
                        {"summa", McpApu::sentitEuroiksi(kredit - debet)}
                    };
                    if( debet) r.insert("debet", McpApu::sentitEuroiksi(debet));
                    if( kredit) r.insert("kredit", McpApu::sentitEuroiksi(kredit));
                    const int vk = v.value("kohdennus").toInt();
                    if( vk && vk != k.id()) {
                        r.insert("kohdennus", vk);
                        r.insert("kohdennus_nimi", McpApu::kohdennuksenNimi(vk));
                    }
                    const QVariantList merkkaukset = v.value("merkkaukset").toList();
                    if( !merkkaukset.isEmpty()) {
                        QJsonArray m;
                        for(const auto& x : merkkaukset) m.append(x.toInt());
                        r.insert("merkkaukset", m);
                    }
                    if( !voimassa(k, pvm)) {
                        r.insert("voimassaolon_ulkopuolella", true);
                        ulkopuolella++;
                    }
                    kaikkiViennit.append(r);
                }
                QJsonObject sivu = McpApu::sivuta(kaikkiViennit, siirtyma, raja);
                sivu.insert("debet_yhteensa", McpApu::sentitEuroiksi(debetYht));
                sivu.insert("kredit_yhteensa", McpApu::sentitEuroiksi(kreditYht));
                vastaus.insert("viennit", sivu);
                if( ulkopuolella)
                    havainnot << QObject::tr("%1 vientiä on kohdennuksen voimassaolon (%2) ulkopuolella.").arg(ulkopuolella).arg(voimassaoloTeksti(k));
            }
            if( !havainnot.isEmpty())
                vastaus.insert("havainnot", QJsonArray::fromStringList(havainnot));
            valmis(McpTulos::ok(vastaus));
        });
    }
};

// ===========================================================================
// kohdennus_luo
// ===========================================================================

/** Kohdennukset tuoreesta GET /kohdennukset -vastauksesta */
QList<Kohdennus> kohdennuksetListasta(const QVariant& vastaus)
{
    QList<Kohdennus> lista;
    for(const auto& item : vastaus.toList()) {
        QVariantMap map = item.toMap();
        lista.append(Kohdennus(map));
    }
    return lista;
}

/** Kohdennuksen vertailtavat tiedot tekstinä (vahvistusikkuna, vertailu) */
struct KohdennusKentat
{
    QString nimi;
    int tyyppi = 0;
    int kuuluu = 0;
    QDate alkaa;
    QDate paattyy;

    static KohdennusKentat kohdennuksesta(const Kohdennus& k)
    {
        KohdennusKentat t;
        t.nimi = k.nimi();
        t.tyyppi = k.tyyppi();
        t.kuuluu = k.tyyppi() == Kohdennus::PROJEKTI ? k.kuuluu() : 0;
        t.alkaa = k.alkaa();
        t.paattyy = k.paattyy();
        return t;
    }
};

QString kuuluuTeksti(int kuuluu, const QList<Kohdennus>& lista)
{
    if( !kuuluu)
        return QString();
    for(const auto& k : lista)
        if( k.id() == kuuluu)
            return QStringLiteral("%1 (id %2)").arg(k.nimi()).arg(kuuluu);
    return QString::number(kuuluu);
}

class KohdennusLuoTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("kohdennus_luo"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Luo uuden kohdennuksen (kustannuspaikka, projekti tai merkkaus) tai muokkaa olemassa olevaa (id annettu). "
            "TÄRKEÄÄ: kutsu AINA ensin kuivaharjoitus=true (oletus), joka ei tallenna mitään vaan palauttaa muutokset. "
            "Näytä ne käyttäjälle ja kutsu vasta sitten uudelleen täsmälleen samoilla parametreilla kuivaharjoitus=false; "
            "Kitsas näyttää vahvistusikkunan (vastattava noin 90 s kuluessa). "
            "Nimen pitää olla uniikki. Projekti voi kuulua kustannuspaikkaan (kuuluu = kustannuspaikan id tai nimi, 0 = ei). "
            "alkaa/paattyy = voimassaolo (VVVV-KK-PP); muokattaessa tyhjä merkkijono poistaa rajan, puuttuva parametri "
            "säilyttää nykyisen. Muokkauksessa puuttuvat kentät säilyvät. Vaatii Kitsaksen perusasetusten muokkausoikeuden. "
            "Tallennuksen jälkeen kohdennus on heti käytettävissä työkaluissa kohdenna ja projekti.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "id": {"type": "integer", "description": "Muokattavan kohdennuksen id. Puuttuu = uusi kohdennus."},
                "nimi": {"type": "string", "description": "Nimi (uniikki). Pakollinen uudelle."},
                "tyyppi": {"type": "string", "enum": ["kustannuspaikka", "projekti", "merkkaus"], "description": "Pakollinen uudelle."},
                "kuuluu": {"type": ["integer", "string"], "description": "Vain projekti: kustannuspaikan id tai nimi, 0 = ei kustannuspaikkaa."},
                "alkaa": {"type": "string", "description": "Voimassaolon alku VVVV-KK-PP. Tyhjä = ei alkupäivää."},
                "paattyy": {"type": "string", "description": "Voimassaolon loppu VVVV-KK-PP. Tyhjä = ei loppupäivää."},
                "kuivaharjoitus": {"type": "boolean", "default": true, "description": "true = vain esikatselu, mitään ei tallenneta. false = tallenna (käyttäjän vahvistuksen jälkeen)."}
            }
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::PERUSASETUKSET; }
    bool kirjoittaa() const override { return true; }

    /** Parametrien tulkinta (synkroninen osa) */
    struct Syote
    {
        int id = 0;
        bool onNimi = false;    QString nimi;
        bool onTyyppi = false;  int tyyppi = 0;
        bool onKuuluu = false;  QJsonValue kuuluu;
        bool onAlkaa = false;   QDate alkaa;
        bool onPaattyy = false; QDate paattyy;
        bool kuivaharjoitus = true;
    };

    static bool lueSyote(const QJsonObject& p, Syote& s, QString& virhe)
    {
        if( annettu(p, "id")) {
            if( !kokonaisluku(p.value("id"), s.id) || s.id < 0) {
                virhe = QObject::tr("Parametri id on virheellinen."); return false;
            }
            if( s.id == 0) {
                virhe = QObject::tr("Kohdennusta 0 (Yleinen) ei voi muokata. Jätä id pois luodaksesi uuden kohdennuksen."); return false;
            }
        }
        if( p.contains("nimi") && !p.value("nimi").isNull()) {
            if( !p.value("nimi").isString()) { virhe = QObject::tr("Parametri nimi pitää olla teksti."); return false; }
            s.nimi = p.value("nimi").toString().simplified();
            if( s.nimi.isEmpty()) { virhe = QObject::tr("Nimi ei voi olla tyhjä."); return false; }
            if( s.nimi.length() > MAKS_NIMEN_PITUUS) { virhe = QObject::tr("Nimi on liian pitkä (enintään %1 merkkiä).").arg(MAKS_NIMEN_PITUUS); return false; }
            s.onNimi = true;
        }
        if( annettu(p, "tyyppi")) {
            if( !tulkitseTyyppi(p.value("tyyppi").toString(), s.tyyppi)) {
                virhe = QObject::tr("Parametrin tyyppi pitää olla kustannuspaikka, projekti tai merkkaus."); return false;
            }
            s.onTyyppi = true;
        }
        if( p.contains("kuuluu") && !p.value("kuuluu").isNull()) {
            s.kuuluu = p.value("kuuluu");
            s.onKuuluu = true;
        }
        auto lueRaja = [&p, &virhe](const char* avain, bool& on, QDate& pvm) {
            if( !p.contains(QLatin1String(avain)) || p.value(QLatin1String(avain)).isNull())
                return true;
            on = true;
            const QString teksti = p.value(QLatin1String(avain)).toString().trimmed();
            if( teksti.isEmpty())
                return true;     // tyhjä = raja pois
            pvm = QDate::fromString(teksti, Qt::ISODate);
            if( !pvm.isValid()) {
                virhe = QObject::tr("Parametri %1 pitää olla muodossa VVVV-KK-PP (tai tyhjä).").arg(QLatin1String(avain));
                return false;
            }
            return true;
        };
        if( !lueRaja("alkaa", s.onAlkaa, s.alkaa) || !lueRaja("paattyy", s.onPaattyy, s.paattyy))
            return false;
        if( !s.id) {
            if( !s.onNimi) { virhe = QObject::tr("Uudelle kohdennukselle tarvitaan nimi."); return false; }
            if( !s.onTyyppi) { virhe = QObject::tr("Uudelle kohdennukselle tarvitaan tyyppi (kustannuspaikka, projekti tai merkkaus)."); return false; }
        }
        s.kuivaharjoitus = totuus(p, "kuivaharjoitus", true);
        return true;
    }

    /** Muutoksen laskenta tuoreesta kohdennuslistasta */
    struct Suunnitelma
    {
        bool uusi = true;
        Kohdennus vanha;            ///< muokattava (uudella tyhjä)
        Kohdennus tallennettava;    ///< Kohdennus::data() lähetetään
        KohdennusKentat ennen;
        KohdennusKentat jalkeen;
        QStringList muuttuneet;
        QStringList varoitukset;
        QVariantMap vanhaData;      ///< vanhan rivin raakadata (muuttumattomuuden tarkistus)
    };

    static bool suunnittele(const Syote& s, const QVariant& raakaLista, Suunnitelma& u, QString& virhe)
    {
        const QList<Kohdennus> lista = kohdennuksetListasta(raakaLista);
        u.uusi = s.id == 0;
        if( !u.uusi) {
            bool loytyi = false;
            for(const auto& item : raakaLista.toList()) {
                if( item.toMap().value("id").toInt() == s.id) {
                    u.vanhaData = item.toMap();
                    loytyi = true;
                    break;
                }
            }
            for(const auto& k : lista)
                if( k.id() == s.id) u.vanha = k;
            if( !loytyi || u.vanha.id() != s.id) {
                virhe = QObject::tr("Kohdennusta id %1 ei ole.").arg(s.id); return false;
            }
            u.ennen = KohdennusKentat::kohdennuksesta(u.vanha);
        }

        // Uusi Kohdennus kuten KohdennusDialog::tallenna (vain käyttöliittymän kentät)
        Kohdennus k;
        if( !u.uusi) {
            k.asetaId(s.id);
            k.nimiKielinen().aseta(u.vanha.nimiKielinen());   // säilytä käännökset
        }
        if( s.onNimi)
            k.asetaNimi(s.nimi, QStringLiteral("fi"));

        const int tyyppi = s.onTyyppi ? s.tyyppi : u.vanha.tyyppi();
        if( tyyppi != Kohdennus::KUSTANNUSPAIKKA && tyyppi != Kohdennus::PROJEKTI && tyyppi != Kohdennus::MERKKAUS) {
            virhe = QObject::tr("Kohdennuksen tyyppi %1 ei ole muokattavissa.").arg(tyyppi); return false;
        }
        k.asetaTyyppi(static_cast<Kohdennus::KohdennusTyyppi>(tyyppi));

        int kuuluu = (!u.uusi && u.vanha.tyyppi() == Kohdennus::PROJEKTI) ? u.vanha.kuuluu() : 0;
        if( s.onKuuluu) {
            if( tyyppi != Kohdennus::PROJEKTI) {
                int nolla = -1;
                if( !(kokonaisluku(s.kuuluu, nolla) && nolla == 0)) {
                    virhe = QObject::tr("kuuluu on käytössä vain projekteilla."); return false;
                }
            } else {
                int id = -1;
                if( kokonaisluku(s.kuuluu, id)) {
                    if( id < 0) { virhe = QObject::tr("kuuluu on virheellinen."); return false; }
                    kuuluu = id;
                } else {
                    const QString nimi = s.kuuluu.toString().trimmed();
                    QList<int> osumat;
                    for(const auto& x : lista)
                        if( x.tyyppi() == Kohdennus::KUSTANNUSPAIKKA && samaNimi(x.nimi(), nimi)) osumat.append(x.id());
                    if( osumat.size() != 1) {
                        virhe = osumat.isEmpty() ? QObject::tr("Kustannuspaikkaa \"%1\" ei löydy.").arg(nimi)
                                                 : QObject::tr("Nimellä \"%1\" löytyy useita kustannuspaikkoja; anna id.").arg(nimi);
                        return false;
                    }
                    kuuluu = osumat.first();
                }
            }
        }
        if( tyyppi == Kohdennus::PROJEKTI) {
            if( kuuluu) {
                bool ok = false;
                for(const auto& x : lista)
                    if( x.id() == kuuluu && x.tyyppi() == Kohdennus::KUSTANNUSPAIKKA) ok = true;
                if( !ok) {
                    virhe = QObject::tr("Kohdennus %1 ei ole kustannuspaikka; projekti voi kuulua vain kustannuspaikkaan.").arg(kuuluu); return false;
                }
            }
            k.asetaKuuluu(kuuluu);
        }

        const QDate alkaa = s.onAlkaa ? s.alkaa : u.vanha.alkaa();
        const QDate paattyy = s.onPaattyy ? s.paattyy : u.vanha.paattyy();
        if( alkaa.isValid() && paattyy.isValid() && alkaa > paattyy) {
            virhe = QObject::tr("Voimassaolon alku %1 on lopun %2 jälkeen.").arg(isoPvm(alkaa), isoPvm(paattyy)); return false;
        }
        // Tyhjää päivää ei aseteta lainkaan (Qt 6: QVariant(QDate()) ei ole null)
        if( alkaa.isValid()) k.asetaAlkaa(alkaa);
        if( paattyy.isValid()) k.asetaPaattyy(paattyy);

        // Nimi uniikki
        const QString nimi = k.nimi();
        if( nimi.trimmed().isEmpty()) {
            virhe = QObject::tr("Kohdennuksella pitää olla nimi."); return false;
        }
        for(const auto& x : lista) {
            if( x.id() == s.id && !u.uusi)
                continue;
            if( samaNimi(x.nimi(), nimi) || samaNimi(x.kaannos(QStringLiteral("fi")), nimi)) {
                virhe = QObject::tr("Nimi \"%1\" on jo käytössä (kohdennus id %2, %3). Nimen pitää olla uniikki.")
                            .arg(nimi).arg(x.id()).arg(tyyppiTeksti(x.tyyppi()));
                return false;
            }
        }

        // Tyypin muutos olemassa olevalle
        if( !u.uusi && tyyppi != u.vanha.tyyppi()) {
            const bool merkkausMuuttuu = tyyppi == Kohdennus::MERKKAUS || u.vanha.tyyppi() == Kohdennus::MERKKAUS;
            if( merkkausMuuttuu && u.vanha.montakoVientia() > 0) {
                virhe = QObject::tr("Kohdennukselle on kirjattu %1 vientiä. Merkkausta ei voi muuttaa kohdennukseksi eikä päinvastoin, "
                                    "koska merkkaukset ja kohdennukset tallennetaan vienneille eri tavoin.").arg(u.vanha.montakoVientia());
                return false;
            }
            if( u.vanha.tyyppi() == Kohdennus::KUSTANNUSPAIKKA) {
                for(const auto& x : lista) {
                    if( x.tyyppi() == Kohdennus::PROJEKTI && x.kuuluu() == s.id) {
                        virhe = QObject::tr("Kustannuspaikkaan kuuluu projekteja (esim. %1), joten sen tyyppiä ei voi muuttaa.").arg(x.nimi());
                        return false;
                    }
                }
            }
            if( u.vanha.montakoVientia() > 0)
                u.varoitukset << QObject::tr("Tyyppi muuttuu, ja kohdennukselle on kirjattu %1 vientiä; raportit muuttuvat vastaavasti.")
                                     .arg(u.vanha.montakoVientia());
        }

        u.tallennettava = k;
        u.jalkeen = KohdennusKentat::kohdennuksesta(k);
        if( u.uusi) {
            u.muuttuneet << QStringLiteral("nimi") << QStringLiteral("tyyppi");
            if( u.jalkeen.kuuluu) u.muuttuneet << QStringLiteral("kuuluu");
            if( alkaa.isValid()) u.muuttuneet << QStringLiteral("alkaa");
            if( paattyy.isValid()) u.muuttuneet << QStringLiteral("paattyy");
        } else {
            if( u.ennen.nimi != u.jalkeen.nimi) u.muuttuneet << QStringLiteral("nimi");
            if( u.ennen.tyyppi != u.jalkeen.tyyppi) u.muuttuneet << QStringLiteral("tyyppi");
            if( u.ennen.kuuluu != u.jalkeen.kuuluu) u.muuttuneet << QStringLiteral("kuuluu");
            if( u.ennen.alkaa != u.jalkeen.alkaa) u.muuttuneet << QStringLiteral("alkaa");
            if( u.ennen.paattyy != u.jalkeen.paattyy) u.muuttuneet << QStringLiteral("paattyy");
            if( (u.muuttuneet.contains(QStringLiteral("alkaa")) || u.muuttuneet.contains(QStringLiteral("paattyy")))
                && u.vanha.montakoVientia() > 0)
                u.varoitukset << QObject::tr("Voimassaolo muuttuu. Kohdennukselle on kirjattu %1 vientiä; voimassaolon ulkopuolelle jäävät "
                                             "viennit säilyvät ennallaan (tarkista työkalulla projekti, kaikki_kaudet=true).")
                                     .arg(u.vanha.montakoVientia());
        }
        return true;
    }

    static QJsonObject kentatJson(const KohdennusKentat& t, const QList<Kohdennus>& lista)
    {
        QJsonObject o{ {"nimi", t.nimi}, {"tyyppi", tyyppiTeksti(t.tyyppi)} };
        if( t.tyyppi == Kohdennus::PROJEKTI) {
            o.insert("kuuluu", t.kuuluu);
            if( t.kuuluu) o.insert("kuuluu_nimi", kuuluuTeksti(t.kuuluu, lista));
        }
        o.insert("alkaa", t.alkaa.isValid() ? QJsonValue(isoPvm(t.alkaa)) : QJsonValue(QJsonValue::Null));
        o.insert("paattyy", t.paattyy.isValid() ? QJsonValue(isoPvm(t.paattyy)) : QJsonValue(QJsonValue::Null));
        return o;
    }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        OpPtr op = aloitaOperaatio(valmisFunktio);
        if( !op) return;

        Syote s;
        QString virhe;
        if( !lueSyote(parametrit, s, virhe)) { op->virhe(virhe); return; }

        McpKutsu::hae(QStringLiteral("/kohdennukset"), McpKutsu::Attribuutit(),
            [op, s](const QVariant& raaka) {
                if( !op->samaKirjanpito()) { op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu.")); return; }
                Suunnitelma u;
                QString virhe;
                if( !suunnittele(s, raaka, u, virhe)) { op->virhe(virhe); return; }
                const QList<Kohdennus> lista = kohdennuksetListasta(raaka);

                QJsonObject tulos;
                tulos.insert("toiminto", u.uusi ? QStringLiteral("luo") : QStringLiteral("muokkaa"));
                if( !u.uusi) {
                    tulos.insert("id", s.id);
                    tulos.insert("ennen", kentatJson(u.ennen, lista));
                }
                tulos.insert("jalkeen", kentatJson(u.jalkeen, lista));
                tulos.insert("muuttuneet", QJsonArray::fromStringList(u.muuttuneet));
                if( !u.varoitukset.isEmpty())
                    tulos.insert("varoitukset", QJsonArray::fromStringList(u.varoitukset));

                if( u.muuttuneet.isEmpty()) {
                    tulos.insert("tallennettu", false);
                    tulos.insert("ohje", QObject::tr("Kohdennus on jo pyydetyn mukainen. Mitään ei tallennettu."));
                    op->lopeta(McpTulos::ok(tulos));
                    return;
                }
                if( s.kuivaharjoitus) {
                    tulos.insert("kuivaharjoitus", true);
                    tulos.insert("tallennettu", false);
                    tulos.insert("ohje", kuivaharjoitusOhje(QStringLiteral("kohdennus_luo")));
                    op->lopeta(McpTulos::ok(tulos));
                    return;
                }
                vahvistaJaTallenna(op, s, u, lista, tulos);
            },
            [op](const QString& virhe) {
                op->virhe(QObject::tr("Kohdennusten haku epäonnistui: %1").arg(virhe));
            });
    }

private:
    static void vahvistaJaTallenna(OpPtr op, const Syote& s, const Suunnitelma& u,
                                   const QList<Kohdennus>& lista, const QJsonObject& esikatselu)
    {
        const int aikaraja = vahvistuksenAikaraja(op, 1);
        if( !aikaraja) {
            op->virhe(QObject::tr("Työkalun aikaa ei jäänyt riittävästi käyttäjän vahvistukselle. Mitään ei tallennettu. Kutsu työkalua uudelleen."));
            return;
        }

        McpVahvistus v = perusVahvistus(
            u.uusi ? QObject::tr("Vahvista uusi kohdennus (MCP)") : QObject::tr("Vahvista kohdennuksen muutos (MCP)"),
            u.uusi ? QObject::tr("<b>Tekoälyavustaja pyytää luomaan uuden kohdennuksen (%1).</b>").arg(tyyppiTeksti(u.jalkeen.tyyppi))
                   : QObject::tr("<b>Tekoälyavustaja pyytää muuttamaan kohdennusta %1 (id %2).</b> Alkuperäiset tiedot "
                                 "varmuuskopioidaan JSON-tiedostoon ennen tallennusta.").arg(u.ennen.nimi.toHtmlEscaped()).arg(s.id),
            u.uusi ? QObject::tr("Luo kohdennus") : QObject::tr("Tallenna muutos"));
        v.sarakkeet = QStringList{ QObject::tr("Kenttä"), QObject::tr("Nykyinen"), QObject::tr("Uusi") };
        auto rivi = [&v, &u](const QString& avain, const QString& otsikko, const QString& ennen, const QString& jalkeen) {
            const bool muuttuu = u.muuttuneet.contains(avain);
            if( u.uusi && jalkeen.isEmpty())
                return;
            v.rivit.append(QStringList{ otsikko, u.uusi ? QString() : ennen, jalkeen });
            v.tyylit.append(u.uusi ? McpVahvistus::Lisataan : (muuttuu ? McpVahvistus::Muutetaan : McpVahvistus::Normaali));
        };
        rivi(QStringLiteral("nimi"), QObject::tr("Nimi"), u.ennen.nimi, u.jalkeen.nimi);
        rivi(QStringLiteral("tyyppi"), QObject::tr("Tyyppi"), u.uusi ? QString() : tyyppiTeksti(u.ennen.tyyppi), tyyppiTeksti(u.jalkeen.tyyppi));
        if( u.jalkeen.tyyppi == Kohdennus::PROJEKTI || u.ennen.tyyppi == Kohdennus::PROJEKTI)
            rivi(QStringLiteral("kuuluu"), QObject::tr("Kustannuspaikka"), kuuluuTeksti(u.ennen.kuuluu, lista), kuuluuTeksti(u.jalkeen.kuuluu, lista));
        rivi(QStringLiteral("alkaa"), QObject::tr("Alkaa"), pvmTeksti(u.ennen.alkaa), pvmTeksti(u.jalkeen.alkaa));
        rivi(QStringLiteral("paattyy"), QObject::tr("Päättyy"), pvmTeksti(u.ennen.paattyy), pvmTeksti(u.jalkeen.paattyy));
        v.varoitukset = u.varoitukset;

        McpVahvistusDialogi::kysy(v, [op, s, u, esikatselu](bool hyvaksytty) {
            if( !op->samaKirjanpito()) {
                op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui vahvistuksen aikana. Mitään ei tallennettu."));
                return;
            }
            if( !hyvaksytty) {
                qInfo() << "MCP: käyttäjä hylkäsi muutoksen kohdennus_luo" << op->kirjanpito;
                op->virhe(QObject::tr(HYLATTY));
                return;
            }
            if( op->kello.elapsed() > VIIMEINEN_KIRJOITUSHETKI_MS) {
                op->virhe(QObject::tr("Aikaraja ylittyi ennen tallennusta. Mitään ei tallennettu; kutsu työkalua uudelleen."));
                return;
            }
            // Tuore tilanne: muutettu toisaalla tai nimi varattu vahvistuksen aikana?
            McpKutsu::hae(QStringLiteral("/kohdennukset"), McpKutsu::Attribuutit(),
                [op, s, u, esikatselu](const QVariant& raaka) {
                    if( !op->samaKirjanpito()) { op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu.")); return; }
                    Suunnitelma uusi;
                    QString virhe;
                    if( !suunnittele(s, raaka, uusi, virhe)) {
                        op->virhe(QObject::tr("Tilanne muuttui vahvistuksen aikana, eikä mitään tallennettu: %1").arg(virhe));
                        return;
                    }
                    if( !u.uusi && uusi.vanhaData != u.vanhaData) {
                        op->virhe(QObject::tr("Kohdennusta muutettiin toisaalla vahvistuksen aikana. Mitään ei tallennettu; "
                                              "aja työkalu uudelleen kuivaharjoituksena."));
                        return;
                    }
                    const QVariantMap data = uusi.tallennettava.data();

                    QJsonObject sisalto;
                    sisalto.insert("selite", QObject::tr("Kohdennuksen tiedot ennen MCP-muutosta (GET /kohdennukset) ja tallennettavaksi "
                                                         "aiottu data (Kohdennus::data). Palautus: muuta kohdennus Kitsaksen "
                                                         "asetuksissa alkuperäisen mukaiseksi."));
                    sisalto.insert("kohdennus_ennen", u.uusi ? QJsonValue(QJsonValue::Null) : QJsonValue(QJsonObject::fromVariantMap(uusi.vanhaData)));
                    sisalto.insert("kohdennus_jalkeen", QJsonObject::fromVariantMap(data));
                    sisalto.insert("pyydetyt_muutokset", esikatselu);
                    QString polku;
                    if( !TositeMuokkaus::kirjoitaVarmuuskopio(QStringLiteral("kohdennus_luo"), sisalto, polku, virhe)) {
                        op->virhe(virhe + QObject::tr(" Mitään ei tallennettu ilman varmuuskopiota."));
                        return;
                    }
                    const QString reitti = u.uusi ? QStringLiteral("/kohdennukset") : QStringLiteral("/kohdennukset/%1").arg(s.id);
                    const KpKysely::Metodi metodi = u.uusi ? KpKysely::POST : KpKysely::PUT;
                    qInfo() << "MCP: kohdennus_luo tallentaa" << reitti << "kirjanpito" << op->kirjanpito;

                    McpKutsu::laheta(reitti, metodi, data,
                        [op, s, uusi, esikatselu, polku](const QVariant& vastaus) {
                            int id = u_id(s, vastaus);
                            takaisinluku(op, uusi, id, esikatselu, polku);
                        },
                        [op, polku](const QString& virhe) {
                            emit kp()->onni(QObject::tr("MCP: kohdennuksen tallennus epäonnistui"), Kirjanpito::Stop);
                            op->virhe(QObject::tr("Kohdennuksen tallennus epäonnistui: %1\nTarkista tilanne Kitsaksen asetuksista. "
                                                  "Varmuuskopio: %2").arg(virhe, QDir::toNativeSeparators(polku)));
                        });
                },
                [op](const QString& virhe) {
                    op->virhe(QObject::tr("Kohdennusten uudelleenluku ennen tallennusta epäonnistui: %1. Mitään ei tallennettu.").arg(virhe));
                });
        }, aikaraja);
    }

    /** Tallennetun kohdennuksen id: muokkauksessa annettu, uudella POST-vastauksesta (0 = ei tiedossa) */
    static int u_id(const Syote& s, const QVariant& vastaus)
    {
        if( s.id)
            return s.id;
        return vastaus.toMap().value("id").toInt();
    }

    static void takaisinluku(OpPtr op, const Suunnitelma& u, int id, const QJsonObject& esikatselu, const QString& polku)
    {
        McpKutsu::hae(QStringLiteral("/kohdennukset"), McpKutsu::Attribuutit(),
            [op, u, id, esikatselu, polku](const QVariant& raaka) {
                const QList<Kohdennus> lista = kohdennuksetListasta(raaka);
                Kohdennus loydetty;
                bool loytyi = false;
                for(const auto& k : lista) {
                    // Uuden id voi puuttua vastauksesta -> haetaan nimellä ja tyypillä
                    if( (id && k.id() == id)
                        || (!id && samaNimi(k.nimi(), u.jalkeen.nimi) && k.tyyppi() == u.jalkeen.tyyppi)) {
                        loydetty = k;
                        loytyi = true;
                        break;
                    }
                }
                // Kitsaksen kohdennusmalli ajan tasalle, jotta uusi kohdennus näkyy heti (kohdenna, raportit)
                if( op->samaKirjanpito())
                    kp()->kohdennukset()->lataa(raaka.toList());

                QStringList poikkeamat;
                if( !loytyi) {
                    poikkeamat << QObject::tr("Tallennettua kohdennusta ei löytynyt takaisin luettaessa.");
                } else {
                    const KohdennusKentat t = KohdennusKentat::kohdennuksesta(loydetty);
                    if( t.nimi != u.jalkeen.nimi) poikkeamat << QObject::tr("Nimi on \"%1\", odotettiin \"%2\".").arg(t.nimi, u.jalkeen.nimi);
                    if( t.tyyppi != u.jalkeen.tyyppi) poikkeamat << QObject::tr("Tyyppi on %1, odotettiin %2.").arg(tyyppiTeksti(t.tyyppi), tyyppiTeksti(u.jalkeen.tyyppi));
                    if( t.kuuluu != u.jalkeen.kuuluu) poikkeamat << QObject::tr("Kustannuspaikka on %1, odotettiin %2.").arg(t.kuuluu).arg(u.jalkeen.kuuluu);
                    if( t.alkaa != u.jalkeen.alkaa) poikkeamat << QObject::tr("Alkaa on %1, odotettiin %2.").arg(isoPvm(t.alkaa), isoPvm(u.jalkeen.alkaa));
                    if( t.paattyy != u.jalkeen.paattyy) poikkeamat << QObject::tr("Päättyy on %1, odotettiin %2.").arg(isoPvm(t.paattyy), isoPvm(u.jalkeen.paattyy));
                }

                QJsonObject tulos = esikatselu;
                tulos.remove("kuivaharjoitus");
                tulos.remove("ohje");
                tulos.insert("tallennettu", true);
                tulos.insert("varmuuskopio", QDir::toNativeSeparators(polku));
                if( loytyi) {
                    tulos.insert("id", loydetty.id());
                    tulos.insert("kohdennus", kohdennusJson(loydetty));
                }
                if( !poikkeamat.isEmpty()) {
                    tulos.insert("tarkistus", QStringLiteral("poikkeamia"));
                    tulos.insert("poikkeamat", QJsonArray::fromStringList(poikkeamat));
                    emit kp()->onni(QObject::tr("MCP: kohdennus tallennettiin, tarkista tiedot"), Kirjanpito::Stop);
                    op->virhe(QObject::tr("Kohdennus tallennettiin, mutta takaisin luettu kohdennus poikkeaa odotetusta:\n- %1\n"
                                          "Tarkista kohdennus Kitsaksen asetuksista. Varmuuskopio: %2")
                                  .arg(poikkeamat.join(QStringLiteral("\n- ")), QDir::toNativeSeparators(polku)));
                    return;
                }
                tulos.insert("tarkistus", QObject::tr("Kohdennus luettiin takaisin ja se vastaa tallennettua."));
                qInfo() << "MCP: kohdennus_luo tallensi kohdennuksen" << loydetty.id() << "varmuuskopio" << polku;
                emit kp()->onni(u.uusi ? QObject::tr("MCP: kohdennus luotu") : QObject::tr("MCP: kohdennus tallennettu"), Kirjanpito::Onnistui);
                op->lopeta(McpTulos::ok(tulos));
            },
            [op, polku](const QString& virhe) {
                // Malli päivitetään silti Kitsaksen omalla tavalla
                if( op->samaKirjanpito())
                    kp()->kohdennukset()->paivita();
                op->virhe(QObject::tr("Kohdennus tallennettiin, mutta sen takaisinluku tarkistusta varten epäonnistui: %1. "
                                      "Tarkista kohdennus Kitsaksen asetuksista. Varmuuskopio: %2")
                              .arg(virhe, QDir::toNativeSeparators(polku)));
            });
    }
};

// ===========================================================================
// kohdenna
// ===========================================================================

struct Kohdistus
{
    int vientiId = 0;
    Kohdennus kohdennus;     ///< id 0 = poista kohdennus (Yleinen)
    bool poista = false;     ///< merkkaus: poista (muuten lisää)
};

QSet<int> merkkausJoukko(const QVariantList& lista)
{
    QSet<int> joukko;
    for(const auto& m : lista)
        joukko.insert(m.toInt());
    return joukko;
}

/** Tallennetun tositteen merkkausten tarkistus (vertaaTallennettuun ei vertaa merkkauksia) */
QStringList vertaaMerkkaukset(const QVariantMap& odotettu, const QVariantMap& luettu)
{
    QMap<int, QSet<int>> luetut;
    for(const auto& v : luettu.value("viennit").toList()) {
        const QVariantMap m = v.toMap();
        luetut.insert(m.value("id").toInt(), merkkausJoukko(m.value("merkkaukset").toList()));
    }
    QStringList p;
    for(const auto& v : odotettu.value("viennit").toList()) {
        const QVariantMap m = v.toMap();
        const int id = m.value("id").toInt();
        if( !id || !luetut.contains(id))
            continue;
        if( merkkausJoukko(m.value("merkkaukset").toList()) != luetut.value(id))
            p << QObject::tr("Vienti %1: merkkaukset poikkeavat odotetusta.").arg(id);
    }
    return p;
}

QJsonObject tositeJson(const Ptr& m)
{
    QJsonObject o;
    o.insert("id", m->id());
    o.insert("tunnus", m->tunnus());
    o.insert("tila", m->alkuperainenTila());
    o.insert("tila_nimi", Tosite::tilateksti(m->alkuperainenTila()));
    o.insert("tyyppi", m->tyyppi());
    o.insert("pvm", isoPvm(m->pvm()));
    o.insert("otsikko", m->otsikko());
    o.insert("muutokset", m->erotJson());
    const QStringList varoitukset = m->varoitukset();
    if( !varoitukset.isEmpty())
        o.insert("varoitukset", QJsonArray::fromStringList(varoitukset));
    return o;
}

QString tositteenNimi(const Ptr& m)
{
    return QObject::tr("%1 (id %2)").arg(m->tunnus()).arg(m->id());
}

/** Tallennusajo: tositteet yksi kerrallaan, takaisinluku ja vertailu */
struct Tallennusajo
{
    OpPtr op;
    QList<Ptr> muokkaukset;
    QJsonObject esikatselu;
    QString varmuuskopio;
    QJsonArray tallennetut;
    int indeksi = 0;
};
using AjoPtr = std::shared_ptr<Tallennusajo>;

void keskeyta(AjoPtr a, const QString& syy)
{
    QStringList tehdyt;
    for(const auto& t : a->tallennetut) {
        const QJsonObject o = t.toObject();
        tehdyt << QObject::tr("%1 (id %2)").arg(o.value("tunnus").toString()).arg(o.value("id").toInt());
    }
    QStringList tekematta;
    for(int i = static_cast<int>(a->tallennetut.size()); i < a->muokkaukset.size(); i++)
        tekematta << tositteenNimi(a->muokkaukset.at(i));

    qWarning() << "MCP: kohdenna keskeytyi:" << syy << "tallennettu:" << tehdyt << "tallentamatta:" << tekematta;
    emit kp()->onni(QObject::tr("MCP: tallennus keskeytyi"), Kirjanpito::Stop);

    QString teksti = syy;
    teksti += QObject::tr("\nTallennettu: %1").arg(tehdyt.isEmpty() ? QObject::tr("ei mitään") : tehdyt.join(", "));
    if( !tekematta.isEmpty())
        teksti += QObject::tr("\nTallentamatta (tai tila epävarma, tarkista Kitsaksessa): %1").arg(tekematta.join(", "));
    if( !a->varmuuskopio.isEmpty())
        teksti += QObject::tr("\nAlkuperäiset tiedot on varmuuskopioitu: %1").arg(QDir::toNativeSeparators(a->varmuuskopio));
    a->op->virhe(teksti);
}

void tallennaSeuraava(AjoPtr a)
{
    if( a->indeksi >= a->muokkaukset.size()) {
        const int n = static_cast<int>(a->tallennetut.size());
        qInfo() << "MCP: kohdenna tallensi" << n << "tositetta, varmuuskopio" << a->varmuuskopio;
        emit kp()->onni(n == 1 ? QObject::tr("MCP: tosite tallennettu") : QObject::tr("MCP: %1 tositetta tallennettu").arg(n),
                        Kirjanpito::Onnistui);
        QJsonObject tulos = a->esikatselu;
        tulos.remove("kuivaharjoitus");
        tulos.remove("ohje");
        tulos.insert("tallennettu", true);
        tulos.insert("tallennetut", a->tallennetut);
        tulos.insert("tarkistus", QObject::tr("Tallennetut tositteet luettiin takaisin ja ne vastaavat tallennettua."));
        tulos.insert("varmuuskopio", QDir::toNativeSeparators(a->varmuuskopio));
        a->op->lopeta(McpTulos::ok(tulos));
        return;
    }
    if( !a->op->samaKirjanpito()) {
        keskeyta(a, QObject::tr("Kitsaksessa avattu kirjanpito vaihtui kesken tallennuksen."));
        return;
    }
    const qint64 kulunut = a->op->kello.elapsed();
    if( kulunut > VIIMEINEN_KIRJOITUSHETKI_MS) {
        keskeyta(a, QObject::tr("Työkalun aikaraja lähestyi, joten tallennus keskeytettiin."));
        return;
    }
    const int aikaraja = static_cast<int>(std::clamp<qint64>(PALVELIMEN_AIKARAJA_MS - kulunut - 8000, 5000, 45000));

    const Ptr m = a->muokkaukset.at(a->indeksi);
    const QVariantMap odotettu = m->tallennettava();
    const int tila = m->alkuperainenTila();
    const int liitteita = static_cast<int>(m->alkuperainen().value("liitteet").toList().size());
    const QString nimi = tositteenNimi(m);

    m->tallenna([a, m, odotettu, tila, liitteita, nimi](const TositeMuokkaus::Tallennettu& r, const QString& virhe) {
        if( !virhe.isEmpty()) {
            keskeyta(a, QObject::tr("Tositteen %1 tallennus epäonnistui: %2").arg(nimi, virhe));
            return;
        }
        QJsonObject o;
        o.insert("id", r.id);
        o.insert("tunnus_ennen", m->tunnus());
        o.insert("tunnus", kp()->tositeTunnus(r.tunniste, r.pvm, r.sarja));
        o.insert("pvm", isoPvm(r.pvm));
        o.insert("tila", r.tila);

        McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(r.id), McpKutsu::Attribuutit(),
            [a, o, odotettu, tila, liitteita, nimi](const QVariant& vastaus) {
                QJsonObject rivi = o;
                QStringList poikkeamat = TositeMuokkaus::vertaaTallennettuun(odotettu, tila, vastaus.toMap(), liitteita);
                poikkeamat << vertaaMerkkaukset(odotettu, vastaus.toMap());
                if( !poikkeamat.isEmpty()) {
                    rivi.insert("tarkistus", QStringLiteral("poikkeamia"));
                    rivi.insert("poikkeamat", QJsonArray::fromStringList(poikkeamat));
                    a->tallennetut.append(rivi);
                    keskeyta(a, QObject::tr("Tosite %1 tallennettiin, mutta takaisin luettu tosite poikkeaa odotetusta:\n- %2\n"
                                            "Tarkista tosite Kitsaksessa.").arg(nimi, poikkeamat.join(QStringLiteral("\n- "))));
                    return;
                }
                rivi.insert("tarkistus", QStringLiteral("ok"));
                a->tallennetut.append(rivi);
                a->indeksi++;
                tallennaSeuraava(a);
            },
            [a, o, nimi](const QString& virhe) {
                QJsonObject rivi = o;
                rivi.insert("tarkistus", QStringLiteral("takaisinluku epäonnistui"));
                a->tallennetut.append(rivi);
                keskeyta(a, QObject::tr("Tosite %1 tallennettiin, mutta sen takaisinluku tarkistusta varten epäonnistui: %2")
                                .arg(nimi, virhe));
            });
    }, aikaraja);
}

/** Hyväksynnän jälkeen: tuore data, esteet uudelleen, varmuuskopio -> tallennus */
void tarkistaJaTallenna(AjoPtr a)
{
    if( !a->op->samaKirjanpito()) {
        a->op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui vahvistuksen aikana. Mitään ei tallennettu."));
        return;
    }
    if( a->op->kello.elapsed() > VIIMEINEN_KIRJOITUSHETKI_MS) {
        a->op->virhe(QObject::tr("Aikaraja ylittyi ennen tallennusta. Mitään ei tallennettu; kutsu työkalua uudelleen."));
        return;
    }
    McpKokoaja* kokoaja = new McpKokoaja(static_cast<int>(a->muokkaukset.size()),
        [a](const QList<QVariant>& tulokset) {
            for(int j = 0; j < a->muokkaukset.size(); j++) {
                const Ptr m = a->muokkaukset.at(j);
                if( !TositeMuokkaus::samaSisalto(tulokset.value(j).toMap(), m->alkuperainen())) {
                    a->op->virhe(QObject::tr("Tositetta %1 muutettiin toisaalla vahvistuksen aikana. Mitään ei tallennettu. "
                                             "Aja työkalu uudelleen kuivaharjoituksena ajantasaisen muutoslistan saamiseksi.")
                                     .arg(tositteenNimi(m)));
                    return;
                }
            }
            if( !a->op->samaKirjanpito()) {
                a->op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
                return;
            }
            // Lukitus tms. voi muuttua vahvistuksen aikana
            QStringList esteet;
            for(const auto& m : a->muokkaukset)
                for(const QString& e : m->esteet())
                    esteet << QStringLiteral("%1: %2").arg(tositteenNimi(m), e);
            if( !esteet.isEmpty()) {
                a->op->virhe(QObject::tr("Tilanne muuttui vahvistuksen aikana, eikä mitään tallennettu:\n- %1")
                                 .arg(esteet.join(QStringLiteral("\n- "))));
                return;
            }
            QJsonArray tositteet;
            for(const auto& m : a->muokkaukset)
                tositteet.append(m->varmuuskopioJson());
            QJsonObject sisalto;
            sisalto.insert("tositteet", tositteet);
            sisalto.insert("pyydetyt_muutokset", a->esikatselu);
            QString polku, virhe;
            if( !TositeMuokkaus::kirjoitaVarmuuskopio(QStringLiteral("kohdenna"), sisalto, polku, virhe)) {
                a->op->virhe(virhe + QObject::tr(" Mitään ei tallennettu ilman varmuuskopiota."));
                return;
            }
            a->varmuuskopio = polku;
            tallennaSeuraava(a);
        },
        [a](const QString& virhe) {
            a->op->virhe(QObject::tr("Tositteiden uudelleenluku ennen tallennusta epäonnistui: %1. Mitään ei tallennettu.").arg(virhe));
        });
    for(int j = 0; j < a->muokkaukset.size(); j++)
        McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(a->muokkaukset.at(j)->id()), McpKutsu::Attribuutit(),
                      kokoaja->okIndeksille(j), kokoaja->virheFunktio());
}

class KohdennaTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("kohdenna"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Kohdentaa vientejä (muuttaa kirjanpitoa): kustannuspaikka tai projekti asetetaan viennin kohdennukseksi "
            "(kohdennus 0 = poista kohdennus), merkkaus lisätään viennin merkkauksiin tai poistetaan niistä "
            "(merkkaus_toiminto lisaa|poista, oletus lisaa; kohdistuskohtainen toiminto ohittaa). "
            "TÄRKEÄÄ: kutsu AINA ensin kuivaharjoitus=true (oletus), joka ei tallenna mitään vaan palauttaa muutokset "
            "tositteittain. Näytä ne käyttäjälle ja kutsu vasta sitten uudelleen täsmälleen samoilla parametreilla "
            "kuivaharjoitus=false; Kitsas näyttää yhden yhteisen vahvistusikkunan (vastattava noin 90 s kuluessa). "
            "Tositteet tallennetaan yksi kerrallaan; jos jokin epäonnistuu, vastaus kertoo, mitkä tallentuivat. "
            "Lukitun kauden tositteisiin ei voi koskea. Kohdennuksen muutos sallitaan myös ALV-ilmoitetulla kaudella "
            "(ei vaikuta ALV:iin). Voimassaolon ulkopuolelle osuva vienti tuottaa varoituksen. "
            "Vientien id:t saat työkaluilla tosite, tilin_viennit ja projekti; uuden kohdennuksen voi luoda työkalulla kohdennus_luo.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "kohdistukset": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {
                            "vienti_id": {"type": "integer", "description": "Viennin id."},
                            "kohdennus": {"type": ["integer", "string"], "description": "Kustannuspaikan, projektin tai merkkauksen id tai nimi. 0 = poista kustannuspaikka/projekti."},
                            "toiminto": {"type": "string", "enum": ["lisaa", "poista"], "description": "Vain merkkaukselle; ohittaa merkkaus_toiminto-parametrin."}
                        },
                        "required": ["vienti_id", "kohdennus"]
                    }
                },
                "merkkaus_toiminto": {"type": "string", "enum": ["lisaa", "poista"], "default": "lisaa", "description": "Lisätäänkö merkkaukset vienneille vai poistetaanko ne."},
                "kuivaharjoitus": {"type": "boolean", "default": true, "description": "true = vain esikatselu, mitään ei tallenneta. false = tallenna (käyttäjän vahvistuksen jälkeen)."}
            },
            "required": ["kohdistukset"]
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_MUOKKAUS; }
    bool kirjoittaa() const override { return true; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        OpPtr op = aloitaOperaatio(valmisFunktio);
        if( !op) return;

        bool oletusPoista = false;
        if( annettu(parametrit, "merkkaus_toiminto")) {
            const QString t = parametrit.value("merkkaus_toiminto").toString().trimmed().toLower();
            if( t == QLatin1String("poista")) oletusPoista = true;
            else if( t != QLatin1String("lisaa") && t != QString::fromUtf8("lisää")) {
                op->virhe(QObject::tr("merkkaus_toiminto pitää olla lisaa tai poista.")); return;
            }
        }
        if( !parametrit.value("kohdistukset").isArray()) {
            op->virhe(QObject::tr("Parametri kohdistukset puuttuu tai ei ole lista [{vienti_id, kohdennus}].")); return;
        }
        const QJsonArray taulu = parametrit.value("kohdistukset").toArray();
        if( taulu.isEmpty()) { op->virhe(QObject::tr("Parametri kohdistukset on tyhjä.")); return; }
        if( taulu.size() > MAKS_KOHDISTUKSIA) {
            op->virhe(QObject::tr("Liikaa kohdistuksia (enintään %1 kerralla).").arg(MAKS_KOHDISTUKSIA)); return;
        }

        QList<Kohdistus> kohdistukset;
        QList<int> vientiIdt;
        QMap<int, int> kohdennusVienneille;     // vienti -> asetettava kohdennus (ristiriitojen tunnistus)
        for(int i = 0; i < taulu.size(); i++) {
            const QString kuka = QObject::tr("kohdistukset[%1]").arg(i);
            if( !taulu.at(i).isObject()) { op->virhe(QObject::tr("%1: pitää olla olio.").arg(kuka)); return; }
            const QJsonObject o = taulu.at(i).toObject();
            Kohdistus k;
            if( !kokonaisluku(o.value("vienti_id"), k.vientiId) || k.vientiId <= 0) {
                op->virhe(QObject::tr("%1: vienti_id puuttuu tai on virheellinen.").arg(kuka)); return;
            }
            if( !o.contains("kohdennus") || o.value("kohdennus").isNull()) {
                op->virhe(QObject::tr("%1: kohdennus puuttuu.").arg(kuka)); return;
            }
            QString virhe;
            if( !etsiKohdennus(o.value("kohdennus"), k.kohdennus, virhe, kuka)) { op->virhe(virhe); return; }
            k.poista = oletusPoista;
            if( annettu(o, "toiminto")) {
                const QString t = o.value("toiminto").toString().trimmed().toLower();
                if( t == QLatin1String("poista")) k.poista = true;
                else if( t == QLatin1String("lisaa") || t == QString::fromUtf8("lisää")) k.poista = false;
                else { op->virhe(QObject::tr("%1: toiminto pitää olla lisaa tai poista.").arg(kuka)); return; }
            }
            if( k.kohdennus.tyyppi() != Kohdennus::MERKKAUS) {
                if( kohdennusVienneille.contains(k.vientiId) && kohdennusVienneille.value(k.vientiId) != k.kohdennus.id()) {
                    op->virhe(QObject::tr("Vienti %1 saa kohdistuksissa kaksi eri kohdennusta; vienillä voi olla vain yksi "
                                          "kustannuspaikka tai projekti (merkkauksia useita).").arg(k.vientiId));
                    return;
                }
                kohdennusVienneille.insert(k.vientiId, k.kohdennus.id());
            }
            if( !vientiIdt.contains(k.vientiId))
                vientiIdt.append(k.vientiId);
            kohdistukset.append(k);
        }
        const bool kuivaharjoitus = totuus(parametrit, "kuivaharjoitus", true);

        // 1. Vientien tositteet
        TositeMuokkaus::haeViennit(vientiIdt, [op, kohdistukset, kuivaharjoitus](const QMap<int, QVariantMap>& sijainnit, const QString& virhe) {
            if( !virhe.isEmpty()) { op->virhe(virhe); return; }

            QList<int> tositeIdt;
            QMap<int, int> vientiTositteella;
            for(const auto& k : kohdistukset) {
                const QVariantMap s = sijainnit.value(k.vientiId);
                if( s.value("tosite_tila").toInt() == Tosite::POISTETTU) {
                    op->virhe(QObject::tr("Vienti %1 on poistetulla tositteella.").arg(k.vientiId));
                    return;
                }
                const int tositeId = s.value("tosite_id").toInt();
                vientiTositteella.insert(k.vientiId, tositeId);
                if( !tositeIdt.contains(tositeId)) tositeIdt.append(tositeId);
            }
            if( tositeIdt.size() > MAKS_TOSITTEITA) {
                op->virhe(QObject::tr("Kohdistukset koskevat %1 tositetta; enintään %2 kerralla. Jaa kohdistukset pienempiin osiin.")
                              .arg(tositeIdt.size()).arg(MAKS_TOSITTEITA));
                return;
            }

            // 2. Tositteiden lataus Tosite-luokalla
            TositeMuokkaus::lataaMonta(tositeIdt, [op, kohdistukset, vientiTositteella, tositeIdt, kuivaharjoitus]
                                       (QList<Ptr> muokkaukset, const QString& virhe) {
                if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                if( !op->samaKirjanpito()) {
                    op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
                    return;
                }

                QList<Ptr> muuttuvat;
                QJsonArray ennallaan;
                QStringList varoitukset;

                for(int t = 0; t < tositeIdt.size(); t++) {
                    const Ptr m = muokkaukset.at(t);
                    QList<TositeVienti> lista = m->viennit();
                    QSet<int> muuttuneet;
                    for(const auto& k : kohdistukset) {
                        if( vientiTositteella.value(k.vientiId) != tositeIdt.at(t))
                            continue;
                        int indeksi = -1;
                        for(int i = 0; i < lista.size(); i++)
                            if( lista.at(i).id() == k.vientiId) { indeksi = i; break; }
                        if( indeksi < 0) {
                            op->virhe(QObject::tr("Vientiä %1 ei löytynyt tositteelta %2.").arg(k.vientiId).arg(m->tunnus()));
                            return;
                        }
                        TositeVienti& v = lista[indeksi];
                        bool muuttui = false;
                        if( k.kohdennus.tyyppi() == Kohdennus::MERKKAUS) {
                            QVariantList merkkaukset = v.merkkaukset();
                            const int mid = k.kohdennus.id();
                            int loytyi = -1;
                            for(int j = 0; j < merkkaukset.size(); j++)
                                if( merkkaukset.at(j).toInt() == mid) { loytyi = j; break; }
                            if( k.poista && loytyi >= 0) {
                                merkkaukset.removeAt(loytyi);
                                muuttui = true;
                            } else if( !k.poista && loytyi < 0) {
                                merkkaukset.append(mid);
                                muuttui = true;
                            }
                            if( muuttui)
                                v.setMerkkaukset(merkkaukset);
                        } else if( v.kohdennus() != k.kohdennus.id()) {
                            v.setKohdennus(k.kohdennus.id());
                            muuttui = true;
                        }
                        if( !muuttui) {
                            if( !ennallaan.contains(QJsonValue(k.vientiId)))
                                ennallaan.append(k.vientiId);
                            continue;
                        }
                        muuttuneet.insert(k.vientiId);

                        // Varoitukset: voimassaolo ja tilin laji
                        const bool lisataan = !(k.kohdennus.tyyppi() == Kohdennus::MERKKAUS && k.poista);
                        if( k.kohdennus.id() && lisataan && !voimassa(k.kohdennus, v.pvm()))
                            varoitukset << QObject::tr("%1: vienti %2 (%3) on kohdennuksen %4 voimassaolon (%5) ulkopuolella.")
                                               .arg(m->tunnus()).arg(k.vientiId).arg(pvmTeksti(v.pvm()), k.kohdennus.nimi(),
                                                                                   voimassaoloTeksti(k.kohdennus));
                        Tili* tili = kp()->tilit()->tili(v.tili());
                        if( k.kohdennus.id() && lisataan && tili && !tili->onko(TiliLaji::TULOS))
                            varoitukset << QObject::tr("%1: vienti %2 on tasetilillä %3; kohdennukset näkyvät yleensä vain tuloslaskelman raporteissa.")
                                               .arg(m->tunnus()).arg(k.vientiId).arg(tili->numero());
                    }
                    if( !muuttuneet.isEmpty()) {
                        // Vain tämän työkalun pyytämänä: merkkaukset saavat muuttua, ja kohdennus/merkkaukset
                        // ovat ALV-neutraaleja (sallitaan ALV-ilmoitetulla kaudella)
                        m->salliKentanMuutos(QStringLiteral("merkkaukset"));
                        m->salliAlvNeutraaliMuutos(QStringLiteral("kohdennus"));
                        m->salliAlvNeutraaliMuutos(QStringLiteral("merkkaukset"));
                        m->asetaViennit(lista);
                        muuttuvat.append(m);
                    }
                }

                if( muuttuvat.isEmpty()) {
                    op->lopeta(McpTulos::ok(QJsonObject{
                        {"tallennettu", false},
                        {"ennallaan", ennallaan},
                        {"ohje", QObject::tr("Kaikilla vienneillä on jo pyydetyt kohdennukset/merkkaukset. Mitään ei tallennettu.")}
                    }));
                    return;
                }

                // 3. Esteet (lukitus, säilyvyys, ALV-lukko muille kuin neutraaleille kentille …)
                QStringList esteet;
                for(const auto& m : muuttuvat)
                    for(const QString& e : m->esteet())
                        esteet << QStringLiteral("%1: %2").arg(m->tunnus(), e);
                if( !esteet.isEmpty()) {
                    op->virhe(QObject::tr("Kohdennusta ei voi tehdä. Mitään ei tallennettu:\n- %1").arg(esteet.join(QStringLiteral("\n- "))));
                    return;
                }

                varoitukset.removeDuplicates();
                QJsonArray tositteet;
                QStringList kaikkiVaroitukset = varoitukset;
                for(const auto& m : muuttuvat) {
                    tositteet.append(tositeJson(m));
                    for(const QString& w : m->varoitukset())
                        kaikkiVaroitukset << QStringLiteral("%1: %2").arg(m->tunnus(), w);
                }
                QJsonObject tulos;
                tulos.insert("kohdistuksia", static_cast<int>(kohdistukset.size()));
                tulos.insert("muuttuvia_tositteita", static_cast<int>(muuttuvat.size()));
                tulos.insert("tositteet", tositteet);
                if( !ennallaan.isEmpty())
                    tulos.insert("ennallaan", ennallaan);
                if( !varoitukset.isEmpty())
                    tulos.insert("varoitukset", QJsonArray::fromStringList(varoitukset));

                if( kuivaharjoitus) {
                    tulos.insert("kuivaharjoitus", true);
                    tulos.insert("tallennettu", false);
                    tulos.insert("ohje", kuivaharjoitusOhje(QStringLiteral("kohdenna")));
                    op->lopeta(McpTulos::ok(tulos));
                    return;
                }

                // 4. Vahvistus ja tallennus
                if( !op->samaKirjanpito()) {
                    op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
                    return;
                }
                const int aikaraja = vahvistuksenAikaraja(op, static_cast<int>(muuttuvat.size()));
                if( !aikaraja) {
                    op->virhe(QObject::tr("Työkalun aikaa ei jäänyt riittävästi käyttäjän vahvistukselle. Mitään ei tallennettu. "
                                          "Kutsu työkalua uudelleen (tarvittaessa pienemmissä osissa)."));
                    return;
                }
                McpVahvistus v = perusVahvistus(
                    QObject::tr("Vahvista vientien kohdennus (MCP)"),
                    QObject::tr("<b>Tekoälyavustaja pyytää muuttamaan vientien kohdennuksia tai merkkauksia %1 tositteella.</b><br>"
                                "Summat, tilit ja ALV eivät muutu. Tositteet tallennetaan yksi kerrallaan. "
                                "Alkuperäiset tiedot varmuuskopioidaan JSON-tiedostoon ennen tallennusta.").arg(muuttuvat.size()),
                    QObject::tr("Tallenna kohdennukset"));
                QStringList tunnukset;
                for(const auto& m : muuttuvat) {
                    tunnukset << m->tunnus();
                    m->lisaaVahvistukseen(v);
                }
                v.tiedot.append(qMakePair(QObject::tr("Tositteet"), tunnukset.join(", ")));
                v.varoitukset = kaikkiVaroitukset;

                AjoPtr a = std::make_shared<Tallennusajo>();
                a->op = op;
                a->muokkaukset = muuttuvat;
                a->esikatselu = tulos;
                McpVahvistusDialogi::kysy(v, [a](bool hyvaksytty) {
                    if( !a->op->samaKirjanpito()) {
                        a->op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui vahvistuksen aikana. Mitään ei tallennettu."));
                        return;
                    }
                    if( !hyvaksytty) {
                        qInfo() << "MCP: käyttäjä hylkäsi muutoksen kohdenna" << a->op->kirjanpito;
                        a->op->virhe(QObject::tr(HYLATTY));
                        return;
                    }
                    tarkistaJaTallenna(a);
                }, aikaraja);
            });
        });
    }
};

} // namespace

void rekisteroiProjektiTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new ProjektiTyokalu);
    lista.append(new KohdennusLuoTyokalu);
    lista.append(new KohdennaTyokalu);
}
