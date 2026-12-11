/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Korjaustyökalut (KIRJOITTAVAT):
 *   tosite_korjaa       olemassa olevan tositteen vientien muutos/lisäys/poisto, pvm, otsikko
 *   korjaustosite_luo   uusi muistiotosite annetuilla vienneillä
 *   erat_kohdista       vientien siirto tase-eriin (setEra), tositteittain yhden vahvistuksen jälkeen
 *
 * Kaikki tallennukset tehdään Kitsaksen omalla Tosite-luokalla (mcp/tositemuokkaus.h), joten
 * tallennusmuoto on sama kuin käyttöliittymässä sekä pilvessä että SQLitessä.
 *
 * Kulku (kaikki kolme):
 *   1. parametrien tarkistus, tositteiden lataus (GET /tositteet/{id}), muutosten soveltaminen
 *   2. esteet: lukitus (pvm <= TilitPaatetty, sekä vanha että uusi), tasapaino, tilit, ALV-lukko,
 *      erätarkistukset, säilyvyys (ettei lataus->tallennus hävitä mitään)
 *   3. kuivaharjoitus (oletus) -> palautetaan muutokset, mitään ei tallenneta
 *   4. muuten: McpVahvistusDialogi::kysy -> hyväksyttynä tositteet luetaan uudelleen ja verrataan
 *      (muutettu toisaalla -> hylätään), esteet tarkistetaan uudelleen, varmuuskopio
 *      (AppDataLocation/mcp-varmuuskopiot/<kirjanpito>/<aika>-<tyokalu>.json), tallennus
 *      Tosite::tallenna(alkuperäinen tila), takaisinluku ja vertailu, kp()->onni().
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"
#include "mcp/mcpvahvistusdialogi.h"
#include "mcp/tositemuokkaus.h"

#include "model/tosite.h"
#include "model/tositevienti.h"
#include "db/kirjanpito.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tositetyyppimodel.h"
#include "db/yhteysmodel.h"
#include "kitsas.h"

#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QVariantMap>
#include <algorithm>
#include <cmath>
#include <memory>

namespace {

// ---------------------------------------------------------------------------
// Vakiot ja apufunktiot
// ---------------------------------------------------------------------------

/** MCP-palvelimen aikaraja työkalulle (mcppalvelin.cpp) */
constexpr qint64 PALVELIMEN_AIKARAJA_MS = 120000;
/** Tämän jälkeen uutta tallennusta ei enää aloiteta */
constexpr qint64 VIIMEINEN_KIRJOITUSHETKI_MS = 105000;
constexpr int MAKS_VIENTEJA = 200;
constexpr int MAKS_KOHDISTUKSIA = 100;
constexpr int MAKS_TOSITTEITA = 20;

using Ptr = TositeMuokkaus::Ptr;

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

/** Desimaaliluku JSON-arvosta (luku tai "12,34") */
bool desimaali(const QJsonValue& arvo, double& tulos)
{
    bool ok = arvo.isDouble();
    if( ok)
        tulos = arvo.toDouble();
    else if( arvo.isString())
        tulos = arvo.toString().trimmed().remove(' ').replace(',', '.').toDouble(&ok);
    return ok && std::isfinite(tulos);
}

/** Ei-negatiivinen rahamäärä euroina -> sentit */
bool rahaa(const QJsonValue& arvo, qlonglong& sentit)
{
    double euroa = 0.0;
    if( !desimaali(arvo, euroa) || euroa < 0.0 || euroa > 1.0e12)
        return false;
    sentit = qRound64(euroa * 100.0);
    return true;
}

QString tallennusTeksti()
{
    return kp()->onkoPilvessa() ? QObject::tr("Kitsas-pilvi") : QObject::tr("paikallinen tiedosto");
}

// ---------------------------------------------------------------------------
// Operaation tila (kirjanpidon vaihdon vahti, aikaraja, valmis kerran)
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

/** Luo operaation; palauttaa nullptr ja vastaa virheellä, jos kirjanpitoa ei ole auki */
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

// ---------------------------------------------------------------------------
// Vientien syöte
// ---------------------------------------------------------------------------

struct VientiSyote
{
    int vientiId = 0;
    bool onTili = false;        int tili = 0;
    bool onSumma = false;       qlonglong debet = 0; qlonglong kredit = 0;
    bool onKohdennus = false;   int kohdennus = 0;
    bool onAlvkoodi = false;    int alvkoodi = 0;
    bool onAlvprosentti = false; double alvprosentti = 0.0;
    bool onSelite = false;      QString selite;
    bool onEra = false;         int era = 0;
    bool onPvm = false;         QDate pvm;
    bool onKumppani = false;    int kumppani = 0;
    bool onPoistoaika = false;  int poistoaika = 0;     // kuukautta, tasapoistoerän avaus
};

/**
 * Lukee yhden viennin syötteen.
 * uusi = true: tili ja debet/kredit pakollisia; sallitaan pvm ja kumppani.
 * uusi = false: vienti_id pakollinen; vain annetut kentät muuttuvat.
 */
bool lueVienti(const QJsonValue& arvo, bool uusi, bool salliPvm, VientiSyote& s, QString& virhe, const QString& kuka)
{
    if( !arvo.isObject()) {
        virhe = QObject::tr("%1: pitää olla olio.").arg(kuka);
        return false;
    }
    const QJsonObject o = arvo.toObject();

    if( !uusi) {
        if( !kokonaisluku(o.value("vienti_id"), s.vientiId) || s.vientiId <= 0) {
            virhe = QObject::tr("%1: vienti_id puuttuu tai on virheellinen.").arg(kuka);
            return false;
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
        s.onTili = true;
    } else if( uusi) {
        virhe = QObject::tr("%1: tili puuttuu.").arg(kuka);
        return false;
    }

    const bool onDebet = annettu(o, "debet");
    const bool onKredit = annettu(o, "kredit");
    if( onDebet || onKredit) {
        if( (onDebet && !rahaa(o.value("debet"), s.debet)) || (onKredit && !rahaa(o.value("kredit"), s.kredit))) {
            virhe = QObject::tr("%1: debet/kredit pitää olla ei-negatiivinen euromäärä (esim. 123.45). "
                                "Käytä vastakkaista puolta negatiivisen sijaan.").arg(kuka);
            return false;
        }
        if( s.debet && s.kredit) {
            virhe = QObject::tr("%1: anna joko debet tai kredit, ei molempia.").arg(kuka);
            return false;
        }
        if( !s.debet && !s.kredit) {
            virhe = uusi ? QObject::tr("%1: summa ei voi olla 0.").arg(kuka)
                         : QObject::tr("%1: summa ei voi olla 0. Poista vienti poista-listalla.").arg(kuka);
            return false;
        }
        s.onSumma = true;
    } else if( uusi) {
        virhe = QObject::tr("%1: debet tai kredit puuttuu.").arg(kuka);
        return false;
    }

    if( annettu(o, "kohdennus")) {
        if( !kokonaisluku(o.value("kohdennus"), s.kohdennus) || s.kohdennus < 0) {
            virhe = QObject::tr("%1: kohdennus pitää olla kohdennuksen id (0 = ei kohdennusta).").arg(kuka);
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
    if( annettu(o, "poistoaika_kk")) {
        if( !kokonaisluku(o.value("poistoaika_kk"), s.poistoaika) || s.poistoaika < 0 || s.poistoaika > 1200) {
            virhe = QObject::tr("%1: poistoaika_kk pitää olla kuukausien määrä 0–1200.").arg(kuka);
            return false;
        }
        s.onPoistoaika = true;
    }
    if( salliPvm && annettu(o, "pvm")) {
        s.pvm = QDate::fromString(o.value("pvm").toString().trimmed(), Qt::ISODate);
        if( !s.pvm.isValid()) {
            virhe = QObject::tr("%1: pvm pitää olla muodossa VVVV-KK-PP.").arg(kuka);
            return false;
        }
        s.onPvm = true;
    }
    if( uusi && annettu(o, "kumppani")) {
        if( !kokonaisluku(o.value("kumppani"), s.kumppani) || s.kumppani <= 0) {
            virhe = QObject::tr("%1: kumppani pitää olla kumppanin id (luku).").arg(kuka);
            return false;
        }
        s.onKumppani = true;
    }
    return true;
}

/** Soveltaa syötteen vientiin TositeVienti-settereillä */
void sovella(TositeVienti& v, const VientiSyote& s, const QMap<int, QString>& kumppanit)
{
    if( s.onPvm) v.setPvm(s.pvm);
    if( s.onTili) v.setTili(s.tili);
    if( s.onSumma) {
        v.remove(QStringLiteral("debet"));
        v.remove(QStringLiteral("kredit"));
        if( s.debet) v.setDebet(s.debet);
        if( s.kredit) v.setKredit(s.kredit);
    }
    if( s.onKohdennus) v.setKohdennus(s.kohdennus);
    if( s.onAlvkoodi) v.setAlvKoodi(s.alvkoodi);
    if( s.onAlvprosentti) v.setAlvProsentti(s.alvprosentti);
    if( s.onSelite) v.setSelite(s.selite);
    if( s.onEra) {
        // -1 olemassa olevalle viennille = oma (uusi) erä = viennin oma id
        const int era = (s.era == Kitsas::UUSI_ERA && v.id()) ? v.id() : s.era;
        v.setEra(era);
    }
    if( s.onPoistoaika) v.setTasaerapoisto(s.poistoaika);
    if( s.onKumppani) {
        QVariantMap kumppani;
        kumppani.insert("id", s.kumppani);
        kumppani.insert("nimi", kumppanit.value(s.kumppani));
        v.setKumppani(kumppani);
    }
}

/** Lukee listan uusia vientejä */
bool lueUudetViennit(const QJsonValue& arvo, const QString& nimi, bool salliPvm, QList<VientiSyote>& lista, QString& virhe)
{
    if( arvo.isUndefined() || arvo.isNull())
        return true;
    if( !arvo.isArray()) {
        virhe = QObject::tr("Parametri %1 pitää olla lista.").arg(nimi);
        return false;
    }
    const QJsonArray taulu = arvo.toArray();
    if( taulu.size() > MAKS_VIENTEJA) {
        virhe = QObject::tr("Parametrissa %1 on liikaa vientejä (enintään %2).").arg(nimi).arg(MAKS_VIENTEJA);
        return false;
    }
    for(int i = 0; i < taulu.size(); i++) {
        VientiSyote s;
        if( !lueVienti(taulu.at(i), true, salliPvm, s, virhe, QObject::tr("%1[%2]").arg(nimi).arg(i)))
            return false;
        lista.append(s);
    }
    return true;
}

/** Hakee kumppanien nimet (GET /kumppanit/{id}) ja varmistaa, että ne ovat olemassa */
void haeKumppanit(const QList<VientiSyote>& viennit,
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

QJsonArray tekstiLista(const QStringList& lista)
{
    return QJsonArray::fromStringList(lista);
}

/** Yhden muokattavan tositteen esikatselu JSON:na */
QJsonObject tositeJson(const Ptr& m)
{
    QJsonObject o;
    if( !m->onkoUusi()) {
        o.insert("id", m->id());
        o.insert("tunnus", m->tunnus());
        o.insert("tila", m->alkuperainenTila());
        o.insert("tila_nimi", Tosite::tilateksti(m->alkuperainenTila()));
        if( m->pvm() != m->alkuperainenPvm())
            o.insert("pvm_ennen", m->alkuperainenPvm().toString(Qt::ISODate));
        const QString vanhaOtsikko = m->alkuperainen().value("otsikko").toString();
        if( vanhaOtsikko != m->otsikko())
            o.insert("otsikko_ennen", vanhaOtsikko);
    } else {
        o.insert("uusi", true);
    }
    o.insert("tyyppi", m->tyyppi());
    o.insert("pvm", m->pvm().toString(Qt::ISODate));
    o.insert("otsikko", m->otsikko());
    o.insert("debet_yhteensa", McpApu::sentitEuroiksi(m->debetSnt()));
    o.insert("kredit_yhteensa", McpApu::sentitEuroiksi(m->kreditSnt()));
    o.insert("muutokset", m->erotJson());
    const QStringList varoitukset = m->varoitukset();
    if( !varoitukset.isEmpty())
        o.insert("varoitukset", tekstiLista(varoitukset));
    return o;
}

QString kuivaharjoitusOhje(const QString& tyokalu)
{
    return QObject::tr("Mitään ei tallennettu. Näytä muutokset ja varoitukset käyttäjälle. Tallenna kutsumalla %1 uudelleen "
                       "TÄSMÄLLEEN samoilla parametreilla ja kuivaharjoitus=false; Kitsas pyytää silloin käyttäjältä vahvistuksen "
                       "omassa ikkunassaan (vastattava noin 90 sekunnin kuluessa).").arg(tyokalu);
}

// ---------------------------------------------------------------------------
// Yhteinen vahvistus- ja tallennuskulku
// ---------------------------------------------------------------------------

struct Tallennusajo
{
    OpPtr op;
    QList<Ptr> muokkaukset;
    QString tyokalu;
    QJsonObject esikatselu;
    QString varmuuskopio;
    QJsonArray tallennetut;
    int indeksi = 0;
};
using AjoPtr = std::shared_ptr<Tallennusajo>;

void tallennaSeuraava(AjoPtr a);

QString tositteenNimi(const Ptr& m)
{
    return m->onkoUusi() ? QObject::tr("uusi tosite \"%1\"").arg(m->otsikko())
                         : QObject::tr("%1 (id %2)").arg(m->tunnus()).arg(m->id());
}

/** Osittainen tai epäonnistunut tallennus: kerrotaan tarkasti, mitkä tallentuivat */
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

    qWarning() << "MCP:" << a->tyokalu << "keskeytyi:" << syy << "tallennettu:" << tehdyt << "tallentamatta:" << tekematta;
    emit kp()->onni(QObject::tr("MCP: tallennus keskeytyi"), Kirjanpito::Stop);

    QString teksti = syy;
    teksti += QObject::tr("\nTallennettu: %1").arg(tehdyt.isEmpty() ? QObject::tr("ei mitään") : tehdyt.join(", "));
    if( !tekematta.isEmpty())
        teksti += QObject::tr("\nTallentamatta (tai tila epävarma, tarkista Kitsaksessa): %1").arg(tekematta.join(", "));
    if( !a->varmuuskopio.isEmpty())
        teksti += QObject::tr("\nAlkuperäiset tiedot on varmuuskopioitu: %1").arg(QDir::toNativeSeparators(a->varmuuskopio));
    a->op->virhe(teksti);
}

void valmistu(AjoPtr a)
{
    const int n = static_cast<int>(a->tallennetut.size());
    qInfo() << "MCP:" << a->tyokalu << "tallensi" << n << "tositetta, varmuuskopio" << a->varmuuskopio;
    emit kp()->onni(n == 1 ? QObject::tr("MCP: tosite tallennettu")
                           : QObject::tr("MCP: %1 tositetta tallennettu").arg(n), Kirjanpito::Onnistui);

    QJsonObject tulos = a->esikatselu;
    tulos.remove("kuivaharjoitus");
    tulos.remove("ohje");
    tulos.insert("tallennettu", true);
    tulos.insert("tallennetut", a->tallennetut);
    tulos.insert("tarkistus", QObject::tr("Tallennetut tositteet luettiin takaisin ja ne vastaavat tallennettua."));
    tulos.insert("varmuuskopio", QDir::toNativeSeparators(a->varmuuskopio));
    a->op->lopeta(McpTulos::ok(tulos));
}

void tallennaSeuraava(AjoPtr a)
{
    if( a->indeksi >= a->muokkaukset.size()) {
        valmistu(a);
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
    const int tila = m->onkoUusi() ? static_cast<int>(Tosite::KIRJANPIDOSSA) : m->alkuperainenTila();
    const int liitteita = m->onkoUusi() ? 0 : static_cast<int>(m->alkuperainen().value("liitteet").toList().size());
    const QString nimi = tositteenNimi(m);

    m->tallenna([a, m, odotettu, tila, liitteita, nimi](const TositeMuokkaus::Tallennettu& r, const QString& virhe) {
        if( !virhe.isEmpty()) {
            keskeyta(a, QObject::tr("Tositteen %1 tallennus epäonnistui: %2").arg(nimi, virhe));
            return;
        }
        QJsonObject o;
        o.insert("id", r.id);
        if( !m->onkoUusi())
            o.insert("tunnus_ennen", m->tunnus());
        o.insert("tunnus", kp()->tositeTunnus(r.tunniste, r.pvm, r.sarja));
        o.insert("tunniste", r.tunniste);
        if( !r.sarja.isEmpty())
            o.insert("sarja", r.sarja);
        o.insert("pvm", r.pvm.toString(Qt::ISODate));
        o.insert("tila", r.tila);
        o.insert("tila_nimi", Tosite::tilateksti(r.tila));

        McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(r.id), McpKutsu::Attribuutit(),
            [a, o, odotettu, tila, liitteita, nimi](const QVariant& vastaus) {
                QJsonObject rivi = o;
                const QStringList poikkeamat = TositeMuokkaus::vertaaTallennettuun(odotettu, tila, vastaus.toMap(), liitteita);
                if( !poikkeamat.isEmpty()) {
                    rivi.insert("tarkistus", QStringLiteral("poikkeamia"));
                    rivi.insert("poikkeamat", tekstiLista(poikkeamat));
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

/** Hyväksynnän jälkeen: kirjanpito, aika, tuore data, esteet, varmuuskopio -> tallennus */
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

    auto jatka = [a]() {
        if( !a->op->samaKirjanpito()) {
            a->op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
            return;
        }
        // Lukitus tms. voi muuttua vahvistuksen aikana -> esteet uudelleen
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
        if( !TositeMuokkaus::kirjoitaVarmuuskopio(a->tyokalu, sisalto, polku, virhe)) {
            a->op->virhe(virhe + QObject::tr(" Mitään ei tallennettu ilman varmuuskopiota."));
            return;
        }
        a->varmuuskopio = polku;
        tallennaSeuraava(a);
    };

    // Tuore data: jos tositetta on muutettu toisaalla vahvistuksen aikana, ei kirjoiteta päälle
    QList<int> indeksit;
    for(int i = 0; i < a->muokkaukset.size(); i++)
        if( !a->muokkaukset.at(i)->onkoUusi()) indeksit.append(i);
    if( indeksit.isEmpty()) {
        jatka();
        return;
    }
    McpKokoaja* kokoaja = new McpKokoaja(static_cast<int>(indeksit.size()),
        [a, indeksit, jatka](const QList<QVariant>& tulokset) {
            for(int j = 0; j < indeksit.size(); j++) {
                const Ptr m = a->muokkaukset.at(indeksit.at(j));
                if( !TositeMuokkaus::samaSisalto(tulokset.value(j).toMap(), m->alkuperainen())) {
                    a->op->virhe(QObject::tr("Tositetta %1 muutettiin toisaalla vahvistuksen aikana. Mitään ei tallennettu. "
                                             "Aja työkalu uudelleen kuivaharjoituksena ajantasaisen muutoslistan saamiseksi.")
                                     .arg(tositteenNimi(m)));
                    return;
                }
            }
            jatka();
        },
        [a](const QString& virhe) {
            a->op->virhe(QObject::tr("Tositteiden uudelleenluku ennen tallennusta epäonnistui: %1. Mitään ei tallennettu.").arg(virhe));
        });
    for(int j = 0; j < indeksit.size(); j++)
        McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(a->muokkaukset.at(indeksit.at(j))->id()), McpKutsu::Attribuutit(),
                      kokoaja->okIndeksille(j), kokoaja->virheFunktio());
}

/** Näyttää vahvistusdialogin ja tallentaa vain hyväksyttäessä */
void vahvistaJaTallenna(OpPtr op, const QList<Ptr>& muokkaukset, McpVahvistus vahvistus,
                        const QString& tyokalu, const QJsonObject& esikatselu)
{
    if( !op->samaKirjanpito()) {
        op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
        return;
    }
    // Dialogi sulkeutuu hyvissä ajoin ennen palvelimen aikarajaa; tallennuksille jätetään aikaa
    const qint64 jaljella = PALVELIMEN_AIKARAJA_MS - op->kello.elapsed();
    const qint64 varaus = 25000 + 3000 * static_cast<qint64>(muokkaukset.size());
    const qint64 sekunnit = (jaljella - varaus) / 1000;
    if( sekunnit < 15) {
        op->virhe(QObject::tr("Työkalun aikaa ei jäänyt riittävästi käyttäjän vahvistukselle. Mitään ei tallennettu. "
                              "Kutsu työkalua uudelleen (tarvittaessa pienemmissä osissa)."));
        return;
    }
    const qint64 yla = McpVahvistusDialogi::OLETUS_AIKARAJA_S;
    const int aikaraja = static_cast<int>(std::min<qint64>(sekunnit, yla));

    AjoPtr a = std::make_shared<Tallennusajo>();
    a->op = op;
    a->muokkaukset = muokkaukset;
    a->tyokalu = tyokalu;
    a->esikatselu = esikatselu;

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

/** Vahvistusikkunan perustiedot */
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

const char* VARMUUSKOPIO_HUOM =
    "Alkuperäiset tiedot varmuuskopioidaan JSON-tiedostoon ennen tallennusta.";

// ---------------------------------------------------------------------------
// tosite_korjaa
// ---------------------------------------------------------------------------

class TositeKorjaaTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tosite_korjaa"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Korjaa olemassa olevan tositteen vientejä (muuttaa kirjanpitoa). TÄRKEÄÄ: kutsu AINA ensin kuivaharjoitus=true "
            "(oletus), joka ei tallenna mitään vaan palauttaa muutokset (ennen/jälkeen) ja varoitukset. Näytä ne käyttäjälle "
            "ja kutsu vasta sitten uudelleen täsmälleen samoilla parametreilla kuivaharjoitus=false; Kitsas näyttää silloin "
            "käyttäjälle vahvistusikkunan (vastattava noin 90 s kuluessa), ja hylkäys palauttaa virheen. "
            "Hae tosite ja vientien id:t ensin työkalulla tosite. muutokset: [{vienti_id, tili?, debet?, kredit?, kohdennus?, "
            "alvkoodi?, alvprosentti?, selite?, era_id?}] – vain annetut kentät muuttuvat; debet/kredit euroina, ei negatiivisia, "
            "anna toinen niistä. lisaa: uudet viennit [{tili, debet|kredit, selite?, kohdennus?, alvkoodi?, alvprosentti?, "
            "era_id?, pvm?, kumppani?}]. poista: poistettavien vientien id:t. pvm siirtää tositteen (ja viennit, joilla oli "
            "tositteen päivä). Debetin ja kreditin pitää täsmätä. ALV-koodi on vain merkintä: ALV-viennit pitää korjata "
            "omina vienteinään. era_id: 0 = ei erää, -1 = viennistä uusi erä, muuten erän avaavan viennin id (samalla tilillä). "
            "Lukitun kauden (tilit päätetty) tositteisiin ei voi koskea. Tosite tallennetaan Kitsaksen omalla tallennuksella "
            "alkuperäisessä tilassaan; alkuperäinen tosite varmuuskopioidaan JSON-tiedostoon ja tallennus tarkistetaan lukemalla takaisin.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "id": {"type": "integer", "description": "Korjattavan tositteen id (ei tositetunnus)."},
                "muutokset": {
                    "type": "array",
                    "description": "Olemassa olevien vientien muutokset. Vain annetut kentät muuttuvat.",
                    "items": {
                        "type": "object",
                        "properties": {
                            "vienti_id": {"type": "integer", "description": "Muutettavan viennin id."},
                            "tili": {"type": "integer", "description": "Uusi tilinumero."},
                            "debet": {"type": ["number", "string"], "description": "Debet euroina (korvaa viennin summan)."},
                            "kredit": {"type": ["number", "string"], "description": "Kredit euroina (korvaa viennin summan)."},
                            "kohdennus": {"type": "integer", "description": "Kohdennuksen id, 0 = ei kohdennusta."},
                            "alvkoodi": {"type": "integer", "description": "ALV-koodi (esim. 0 = ei alv, 11 = myynti netto, 21 = osto netto)."},
                            "alvprosentti": {"type": ["number", "string"], "description": "ALV-prosentti, esim. 25.5."},
                            "selite": {"type": "string"},
                            "poistoaika_kk": {"type": "integer", "description": "Tasapoistotilin (APT) erän poistoaika kuukausina; tallentuu erän avaavaan vientiin, josta Kitsaan poistolaskelma sen lukee. 0 poistaa."},
                            "era_id": {"type": "integer", "description": "0 = ei erää, -1 tai oma vienti_id = uusi erä, muuten erän avaavan viennin id."}
                        },
                        "required": ["vienti_id"]
                    }
                },
                "lisaa": {
                    "type": "array",
                    "description": "Uudet viennit tositteelle.",
                    "items": {
                        "type": "object",
                        "properties": {
                            "tili": {"type": "integer"},
                            "debet": {"type": ["number", "string"]},
                            "kredit": {"type": ["number", "string"]},
                            "selite": {"type": "string", "description": "Oletus: tositteen otsikko."},
                            "poistoaika_kk": {"type": "integer", "description": "Tasapoistotilin (APT) erän poistoaika kuukausina; tallentuu erän avaavaan vientiin, josta Kitsaan poistolaskelma sen lukee. 0 poistaa."},
                            "kohdennus": {"type": "integer"},
                            "alvkoodi": {"type": "integer"},
                            "alvprosentti": {"type": ["number", "string"]},
                            "era_id": {"type": "integer", "description": "0 = ei erää, -1 = uusi erä, muuten erän avaavan viennin id."},
                            "pvm": {"type": "string", "description": "VVVV-KK-PP, oletus tositteen päivä."},
                            "kumppani": {"type": "integer", "description": "Kumppanin id."}
                        },
                        "required": ["tili"]
                    }
                },
                "poista": {"type": "array", "items": {"type": "integer"}, "description": "Poistettavien vientien id:t."},
                "pvm": {"type": "string", "description": "Tositteen uusi päivä VVVV-KK-PP."},
                "otsikko": {"type": "string", "description": "Tositteen uusi otsikko."},
                "kuivaharjoitus": {"type": "boolean", "default": true, "description": "true = vain esikatselu, mitään ei tallenneta. false = tallenna (käyttäjän vahvistuksen jälkeen)."}
            },
            "required": ["id"]
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_MUOKKAUS; }
    bool kirjoittaa() const override { return true; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        OpPtr op = aloitaOperaatio(valmisFunktio);
        if( !op) return;

        int tositeId = 0;
        if( !kokonaisluku(parametrit.value("id"), tositeId) || tositeId <= 0) {
            op->virhe(QObject::tr("Parametri id puuttuu tai on virheellinen (tositteen id, luku)."));
            return;
        }

        QString virhe;
        // muutokset
        QList<VientiSyote> muutokset;
        QSet<int> muutettavat;
        const QJsonValue muutoksetArvo = parametrit.value("muutokset");
        if( !muutoksetArvo.isUndefined() && !muutoksetArvo.isNull()) {
            if( !muutoksetArvo.isArray()) {
                op->virhe(QObject::tr("Parametri muutokset pitää olla lista."));
                return;
            }
            const QJsonArray taulu = muutoksetArvo.toArray();
            if( taulu.size() > MAKS_VIENTEJA) {
                op->virhe(QObject::tr("Liikaa muutoksia (enintään %1).").arg(MAKS_VIENTEJA));
                return;
            }
            for(int i = 0; i < taulu.size(); i++) {
                VientiSyote s;
                if( !lueVienti(taulu.at(i), false, false, s, virhe, QObject::tr("muutokset[%1]").arg(i))) {
                    op->virhe(virhe);
                    return;
                }
                if( muutettavat.contains(s.vientiId)) {
                    op->virhe(QObject::tr("Vienti %1 esiintyy muutoksissa useammin kuin kerran.").arg(s.vientiId));
                    return;
                }
                muutettavat.insert(s.vientiId);
                muutokset.append(s);
            }
        }
        // poista
        QList<int> poistettavat;
        const QJsonValue poistaArvo = parametrit.value("poista");
        if( !poistaArvo.isUndefined() && !poistaArvo.isNull()) {
            if( !poistaArvo.isArray()) {
                op->virhe(QObject::tr("Parametri poista pitää olla lista vientien id:itä."));
                return;
            }
            for(const QJsonValue& arvo : poistaArvo.toArray()) {
                int id = 0;
                if( !kokonaisluku(arvo, id) || id <= 0) {
                    op->virhe(QObject::tr("Parametrissa poista on virheellinen viennin id."));
                    return;
                }
                if( poistettavat.contains(id) || muutettavat.contains(id)) {
                    op->virhe(QObject::tr("Vienti %1 on poistettavissa useammin kuin kerran tai sekä muutoksissa että poistoissa.").arg(id));
                    return;
                }
                poistettavat.append(id);
            }
        }
        // lisaa
        QList<VientiSyote> lisattavat;
        if( !lueUudetViennit(parametrit.value("lisaa"), QStringLiteral("lisaa"), true, lisattavat, virhe)) {
            op->virhe(virhe);
            return;
        }
        // pvm, otsikko
        QDate uusiPvm;
        if( annettu(parametrit, "pvm")) {
            uusiPvm = QDate::fromString(parametrit.value("pvm").toString().trimmed(), Qt::ISODate);
            if( !uusiPvm.isValid()) {
                op->virhe(QObject::tr("Parametri pvm pitää olla muodossa VVVV-KK-PP."));
                return;
            }
        }
        const bool onOtsikko = parametrit.contains("otsikko") && !parametrit.value("otsikko").isNull();
        const QString uusiOtsikko = parametrit.value("otsikko").toString().trimmed();
        if( onOtsikko && uusiOtsikko.isEmpty()) {
            op->virhe(QObject::tr("Otsikko ei voi olla tyhjä."));
            return;
        }
        if( muutokset.isEmpty() && poistettavat.isEmpty() && lisattavat.isEmpty() && !uusiPvm.isValid() && !onOtsikko) {
            op->virhe(QObject::tr("Ei muutoksia: anna vähintään yksi muutokset-, lisaa- tai poista-rivi, pvm tai otsikko."));
            return;
        }
        const bool kuivaharjoitus = totuus(parametrit, "kuivaharjoitus", true);

        haeKumppanit(lisattavat, [op, tositeId, muutokset, poistettavat, lisattavat, uusiPvm, onOtsikko, uusiOtsikko, kuivaharjoitus]
                     (const QMap<int, QString>& kumppanit, const QString& virhe) {
            if( !virhe.isEmpty()) { op->virhe(virhe); return; }

            TositeMuokkaus::lataa(tositeId, [op, muutokset, poistettavat, lisattavat, uusiPvm, onOtsikko, uusiOtsikko,
                                             kuivaharjoitus, kumppanit](Ptr m, const QString& virhe) {
                if( !m) { op->virhe(virhe); return; }
                if( !op->samaKirjanpito()) {
                    op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
                    return;
                }

                if( uusiPvm.isValid())
                    m->asetaPvm(uusiPvm);
                if( onOtsikko)
                    m->asetaOtsikko(uusiOtsikko);

                QList<TositeVienti> lista = m->viennit();
                auto etsi = [&lista](int id) {
                    for(int i = 0; i < lista.size(); i++)
                        if( lista.at(i).id() == id) return i;
                    return -1;
                };
                auto idLista = [&lista]() {
                    QStringList idt;
                    for(const auto& v : lista) idt << QString::number(v.id());
                    return idt.join(", ");
                };

                QList<TositeMuokkaus::EraMuutos> eraMuutokset;
                QSet<int> kasiteltavat;

                for(const auto& s : muutokset) {
                    const int i = etsi(s.vientiId);
                    if( i < 0) {
                        op->virhe(QObject::tr("Vientiä %1 ei ole tositteella %2. Tositteen viennit: %3.")
                                      .arg(s.vientiId).arg(m->tunnus(), idLista()));
                        return;
                    }
                    const TositeVienti vanha = lista.at(i);
                    sovella(lista[i], s, kumppanit);
                    TositeMuokkaus::EraMuutos e;
                    e.vientiId = s.vientiId;
                    e.vanhaTili = vanha.tili();
                    e.vanhaEra = vanha.eraId();
                    e.uusiTili = lista.at(i).tili();
                    e.uusiEra = lista.at(i).eraId();
                    if( e.uusiEra != e.vanhaEra) kasiteltavat.insert(s.vientiId);
                    eraMuutokset.append(e);
                }
                for(int id : poistettavat) {
                    const int i = etsi(id);
                    if( i < 0) {
                        op->virhe(QObject::tr("Poistettavaa vientiä %1 ei ole tositteella %2. Tositteen viennit: %3.")
                                      .arg(id).arg(m->tunnus(), idLista()));
                        return;
                    }
                    TositeMuokkaus::EraMuutos e;
                    e.vientiId = id;
                    e.vanhaTili = e.uusiTili = lista.at(i).tili();
                    e.vanhaEra = e.uusiEra = lista.at(i).eraId();
                    e.poistetaan = true;
                    kasiteltavat.insert(id);
                    eraMuutokset.append(e);
                    lista.removeAt(i);
                }
                for(const auto& s : lisattavat) {
                    TositeVienti v;
                    v.setPvm(m->pvm());
                    sovella(v, s, kumppanit);
                    if( v.eraId()) {
                        TositeMuokkaus::EraMuutos e;
                        e.uusiTili = v.tili();
                        e.uusiEra = v.eraId();
                        eraMuutokset.append(e);
                    }
                    lista.append(v);
                }
                m->asetaViennit(lista);

                TositeMuokkaus::tarkistaErat(eraMuutokset, kasiteltavat,
                    [op, m, kuivaharjoitus](const QStringList& eraEsteet, const QString& virhe) {
                        if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                        if( !op->samaKirjanpito()) {
                            op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
                            return;
                        }
                        QStringList esteet = m->esteet();
                        esteet << eraEsteet;
                        if( !esteet.isEmpty()) {
                            op->virhe(QObject::tr("Tositetta %1 ei voi korjata näin. Mitään ei tallennettu:\n- %2")
                                          .arg(m->tunnus(), esteet.join(QStringLiteral("\n- "))));
                            return;
                        }
                        if( !m->onkoMuutoksia()) {
                            op->lopeta(McpTulos::ok(QJsonObject{
                                {"tallennettu", false},
                                {"tosite", tositeJson(m)},
                                {"ohje", QObject::tr("Annetut muutokset eivät muuta tositetta. Mitään ei tallennettu.")}
                            }));
                            return;
                        }

                        QJsonObject tulos;
                        tulos.insert("tosite", tositeJson(m));
                        if( kuivaharjoitus) {
                            tulos.insert("kuivaharjoitus", true);
                            tulos.insert("tallennettu", false);
                            tulos.insert("ohje", kuivaharjoitusOhje(QStringLiteral("tosite_korjaa")));
                            op->lopeta(McpTulos::ok(tulos));
                            return;
                        }

                        McpVahvistus v = perusVahvistus(
                            QObject::tr("Vahvista tositteen korjaus (MCP)"),
                            QObject::tr("<b>Tekoälyavustaja pyytää korjaamaan tositetta %1.</b><br>"
                                        "Tarkista muutokset huolellisesti. %2")
                                .arg(m->tunnus().toHtmlEscaped(), QObject::tr(VARMUUSKOPIO_HUOM)),
                            QObject::tr("Tallenna korjaus"));
                        v.tiedot.append(qMakePair(QObject::tr("Tosite"), QObject::tr("%1 (id %2)").arg(m->tunnus()).arg(m->id())));
                        v.tiedot.append(qMakePair(QObject::tr("Tila"), Tosite::tilateksti(m->alkuperainenTila())));
                        v.tiedot.append(qMakePair(QObject::tr("Päivä"), m->pvm().toString(QStringLiteral("dd.MM.yyyy"))));
                        v.tiedot.append(qMakePair(QObject::tr("Otsikko"), m->otsikko()));
                        m->lisaaVahvistukseen(v);
                        v.varoitukset = m->varoitukset();
                        v.lisatieto = summaTeksti(m).toHtmlEscaped();
                        vahvistaJaTallenna(op, QList<Ptr>{ m }, v, QStringLiteral("tosite_korjaa"), tulos);
                    });
            });
        });
    }
};

// ---------------------------------------------------------------------------
// korjaustosite_luo
// ---------------------------------------------------------------------------

class KorjaustositeLuoTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("korjaustosite_luo"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Luo uuden muistiotositteen (korjausviennit) annetuilla vienneillä (muuttaa kirjanpitoa). TÄRKEÄÄ: kutsu AINA "
            "ensin kuivaharjoitus=true (oletus), joka ei tallenna mitään vaan palauttaa luotavat viennit ja varoitukset. "
            "Näytä ne käyttäjälle ja kutsu vasta sitten uudelleen täsmälleen samoilla parametreilla kuivaharjoitus=false; "
            "Kitsas näyttää silloin vahvistusikkunan (vastattava noin 90 s kuluessa). "
            "viennit: [{tili, debet|kredit (euroina, ei negatiivisia), selite?, kohdennus?, alvkoodi?, alvprosentti?, era_id?, "
            "kumppani? (id)}], vähintään kaksi, debetin ja kreditin pitää täsmätä. era_id: 0 = ei erää, -1 = uusi erä, "
            "muuten erän avaavan viennin id (samalla tilillä) – esim. avoimen erän nollaus. Lukitulle kaudelle ei voi kirjata. "
            "ALV-koodi on vain merkintä: ALV-viennit pitää antaa omina vienteinään. Palauttaa uuden tositteen id:n ja tunnisteen.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "pvm": {"type": "string", "description": "Tositteen päivä VVVV-KK-PP."},
                "otsikko": {"type": "string", "description": "Tositteen otsikko, esim. 'Korjaus: ostovelan kohdistus'."},
                "viennit": {
                    "type": "array",
                    "items": {
                        "type": "object",
                        "properties": {
                            "tili": {"type": "integer"},
                            "debet": {"type": ["number", "string"]},
                            "kredit": {"type": ["number", "string"]},
                            "selite": {"type": "string", "description": "Oletus: otsikko."},
                            "poistoaika_kk": {"type": "integer", "description": "Tasapoistotilin (APT) erän poistoaika kuukausina; tallentuu erän avaavaan vientiin, josta Kitsaan poistolaskelma sen lukee. 0 poistaa."},
                            "kohdennus": {"type": "integer"},
                            "alvkoodi": {"type": "integer"},
                            "alvprosentti": {"type": ["number", "string"]},
                            "era_id": {"type": "integer", "description": "0 = ei erää, -1 = uusi erä, muuten erän avaavan viennin id."},
                            "kumppani": {"type": "integer", "description": "Kumppanin id."}
                        },
                        "required": ["tili"]
                    }
                },
                "kuivaharjoitus": {"type": "boolean", "default": true, "description": "true = vain esikatselu, mitään ei tallenneta. false = tallenna (käyttäjän vahvistuksen jälkeen)."}
            },
            "required": ["pvm", "otsikko", "viennit"]
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_MUOKKAUS; }
    bool kirjoittaa() const override { return true; }

    void suorita(const QJsonObject& parametrit, McpValmis valmisFunktio) override
    {
        OpPtr op = aloitaOperaatio(valmisFunktio);
        if( !op) return;

        const QDate pvm = QDate::fromString(parametrit.value("pvm").toString().trimmed(), Qt::ISODate);
        if( !pvm.isValid()) {
            op->virhe(QObject::tr("Parametri pvm puuttuu tai on virheellinen (VVVV-KK-PP)."));
            return;
        }
        const QDate paatetty = kp()->tilitpaatetty();
        if( paatetty.isValid() && pvm <= paatetty) {
            op->virhe(QObject::tr("Päivä %1 on lukitulla kaudella (tilit päätetty %2). Lukitulle kaudelle ei voi kirjata.")
                          .arg(pvm.toString(Qt::ISODate), paatetty.toString(Qt::ISODate)));
            return;
        }
        const QString otsikko = parametrit.value("otsikko").toString().trimmed();
        if( otsikko.isEmpty()) {
            op->virhe(QObject::tr("Parametri otsikko puuttuu."));
            return;
        }
        QString virhe;
        QList<VientiSyote> syotteet;
        if( !parametrit.value("viennit").isArray()) {
            op->virhe(QObject::tr("Parametri viennit puuttuu tai ei ole lista."));
            return;
        }
        if( !lueUudetViennit(parametrit.value("viennit"), QStringLiteral("viennit"), false, syotteet, virhe)) {
            op->virhe(virhe);
            return;
        }
        if( syotteet.size() < 2) {
            op->virhe(QObject::tr("Anna vähintään kaksi vientiä (debet ja kredit)."));
            return;
        }
        const bool kuivaharjoitus = totuus(parametrit, "kuivaharjoitus", true);

        haeKumppanit(syotteet, [op, pvm, otsikko, syotteet, kuivaharjoitus](const QMap<int, QString>& kumppanit, const QString& virhe) {
            if( !virhe.isEmpty()) { op->virhe(virhe); return; }
            if( !op->samaKirjanpito()) {
                op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
                return;
            }

            Ptr m = TositeMuokkaus::uusi(TositeTyyppi::MUISTIO, pvm, otsikko);
            QList<TositeVienti> lista;
            QList<TositeMuokkaus::EraMuutos> eraMuutokset;
            for(const auto& s : syotteet) {
                TositeVienti v;
                v.setPvm(pvm);
                sovella(v, s, kumppanit);
                if( v.eraId()) {
                    TositeMuokkaus::EraMuutos e;
                    e.uusiTili = v.tili();
                    e.uusiEra = v.eraId();
                    eraMuutokset.append(e);
                }
                lista.append(v);
            }
            m->asetaViennit(lista);

            TositeMuokkaus::tarkistaErat(eraMuutokset, QSet<int>(),
                [op, m, kuivaharjoitus](const QStringList& eraEsteet, const QString& virhe) {
                    if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                    QStringList esteet = m->esteet();
                    esteet << eraEsteet;
                    if( !esteet.isEmpty()) {
                        op->virhe(QObject::tr("Korjaustositetta ei voi luoda näin. Mitään ei tallennettu:\n- %1")
                                      .arg(esteet.join(QStringLiteral("\n- "))));
                        return;
                    }
                    QJsonObject tulos;
                    tulos.insert("tosite", tositeJson(m));
                    if( kuivaharjoitus) {
                        tulos.insert("kuivaharjoitus", true);
                        tulos.insert("tallennettu", false);
                        tulos.insert("ohje", kuivaharjoitusOhje(QStringLiteral("korjaustosite_luo")));
                        op->lopeta(McpTulos::ok(tulos));
                        return;
                    }
                    McpVahvistus v = perusVahvistus(
                        QObject::tr("Vahvista korjaustositteen luonti (MCP)"),
                        QObject::tr("<b>Tekoälyavustaja pyytää kirjaamaan uuden muistiotositteen.</b><br>"
                                    "Tarkista viennit huolellisesti ennen hyväksymistä."),
                        QObject::tr("Kirjaa tosite"));
                    v.tiedot.append(qMakePair(QObject::tr("Tositelaji"), QObject::tr("Muistio")));
                    v.tiedot.append(qMakePair(QObject::tr("Päivä"), m->pvm().toString(QStringLiteral("dd.MM.yyyy"))));
                    v.tiedot.append(qMakePair(QObject::tr("Otsikko"), m->otsikko()));
                    m->lisaaVahvistukseen(v);
                    v.varoitukset = m->varoitukset();
                    v.lisatieto = summaTeksti(m).toHtmlEscaped();
                    vahvistaJaTallenna(op, QList<Ptr>{ m }, v, QStringLiteral("korjaustosite_luo"), tulos);
                });
        });
    }
};

// ---------------------------------------------------------------------------
// erat_kohdista
// ---------------------------------------------------------------------------

struct Kohdistus
{
    int vientiId = 0;
    int eraId = 0;
};

class EratKohdistaTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("erat_kohdista"); }

    QString kuvaus() const override
    {
        return QObject::tr(
            "Kohdistaa vientejä tase-eriin (muuttaa kirjanpitoa): esim. maksu ostovelan tai myyntisaamisen erään. "
            "TÄRKEÄÄ: kutsu AINA ensin kuivaharjoitus=true (oletus), joka ei tallenna mitään vaan palauttaa muutokset "
            "tositteittain. Näytä ne käyttäjälle ja kutsu vasta sitten uudelleen täsmälleen samoilla parametreilla "
            "kuivaharjoitus=false; Kitsas näyttää yhden yhteisen vahvistusikkunan (vastattava noin 90 s kuluessa). "
            "kohdistukset: [{vienti_id, era_id}] – era_id 0 = erittelemättömiin (ei erää), era_id = vienti_id = viennistä "
            "uusi erä, muuten erän avaavan viennin id; kohde-erän pitää olla samalla tilillä. Erän avaavaa vientiä ei voi "
            "siirtää, jos erään kuuluu muita vientejä, joita ei siirretä samalla. Tositteet tallennetaan yksi kerrallaan; "
            "jos jokin epäonnistuu, vastaus kertoo, mitkä tallentuivat. Lukitun kauden tositteisiin ei voi koskea. "
            "Avoimet erät ja kohdistusehdotukset saat työkaluilla tase_erat ja eran_viennit.");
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
                            "vienti_id": {"type": "integer", "description": "Siirrettävän viennin id."},
                            "era_id": {"type": "integer", "description": "0 = ei erää, sama kuin vienti_id = uusi erä, muuten erän avaavan viennin id."}
                        },
                        "required": ["vienti_id", "era_id"]
                    }
                },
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

        if( !parametrit.value("kohdistukset").isArray()) {
            op->virhe(QObject::tr("Parametri kohdistukset puuttuu tai ei ole lista [{vienti_id, era_id}]."));
            return;
        }
        const QJsonArray taulu = parametrit.value("kohdistukset").toArray();
        if( taulu.isEmpty()) {
            op->virhe(QObject::tr("Parametri kohdistukset on tyhjä."));
            return;
        }
        if( taulu.size() > MAKS_KOHDISTUKSIA) {
            op->virhe(QObject::tr("Liikaa kohdistuksia (enintään %1 kerralla).").arg(MAKS_KOHDISTUKSIA));
            return;
        }
        QList<Kohdistus> kohdistukset;
        QList<int> vientiIdt;
        for(int i = 0; i < taulu.size(); i++) {
            const QJsonObject o = taulu.at(i).toObject();
            Kohdistus k;
            if( !kokonaisluku(o.value("vienti_id"), k.vientiId) || k.vientiId <= 0) {
                op->virhe(QObject::tr("kohdistukset[%1]: vienti_id puuttuu tai on virheellinen.").arg(i));
                return;
            }
            if( !kokonaisluku(o.value("era_id"), k.eraId) || k.eraId < Kitsas::UUSI_ERA) {
                op->virhe(QObject::tr("kohdistukset[%1]: era_id puuttuu tai on virheellinen (0, viennin oma id tai erän avaavan viennin id).").arg(i));
                return;
            }
            if( k.eraId == Kitsas::UUSI_ERA)
                k.eraId = k.vientiId;
            if( vientiIdt.contains(k.vientiId)) {
                op->virhe(QObject::tr("Vienti %1 esiintyy kohdistuksissa useammin kuin kerran.").arg(k.vientiId));
                return;
            }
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
                const int tositeId = s.value("tosite_id").toInt();
                if( s.value("tosite_tila").toInt() == Tosite::POISTETTU) {
                    op->virhe(QObject::tr("Vienti %1 on poistetulla tositteella.").arg(k.vientiId));
                    return;
                }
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

                QList<TositeMuokkaus::EraMuutos> eraMuutokset;
                QSet<int> kasiteltavat;
                QList<Ptr> muuttuvat;
                QJsonArray ennallaan;

                for(int t = 0; t < tositeIdt.size(); t++) {
                    const Ptr m = muokkaukset.at(t);
                    QList<TositeVienti> lista = m->viennit();
                    bool muuttui = false;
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
                        const int vanhaEra = v.eraId();
                        if( vanhaEra == k.eraId) {
                            ennallaan.append(k.vientiId);
                            continue;
                        }
                        v.setEra(k.eraId);
                        muuttui = true;
                        kasiteltavat.insert(k.vientiId);
                        TositeMuokkaus::EraMuutos e;
                        e.vientiId = k.vientiId;
                        e.vanhaTili = e.uusiTili = v.tili();
                        e.vanhaEra = vanhaEra;
                        e.uusiEra = k.eraId;
                        eraMuutokset.append(e);
                    }
                    if( muuttui) {
                        m->asetaViennit(lista);
                        muuttuvat.append(m);
                    }
                }

                if( muuttuvat.isEmpty()) {
                    op->lopeta(McpTulos::ok(QJsonObject{
                        {"tallennettu", false},
                        {"ennallaan", ennallaan},
                        {"ohje", QObject::tr("Kaikki viennit ovat jo pyydetyissä erissä. Mitään ei tallennettu.")}
                    }));
                    return;
                }

                // 3. Erätarkistukset (kohde-erän tili, erän avaavien vientien muut jäsenet)
                TositeMuokkaus::tarkistaErat(eraMuutokset, kasiteltavat,
                    [op, muuttuvat, ennallaan, kuivaharjoitus, kohdistukset](const QStringList& eraEsteet, const QString& virhe) {
                        if( !virhe.isEmpty()) { op->virhe(virhe); return; }
                        if( !op->samaKirjanpito()) {
                            op->virhe(QObject::tr("Kitsaksessa avattu kirjanpito vaihtui. Mitään ei tallennettu."));
                            return;
                        }
                        QStringList esteet = eraEsteet;
                        for(const auto& m : muuttuvat)
                            for(const QString& e : m->esteet())
                                esteet << QStringLiteral("%1: %2").arg(m->tunnus(), e);
                        if( !esteet.isEmpty()) {
                            op->virhe(QObject::tr("Kohdistusta ei voi tehdä. Mitään ei tallennettu:\n- %1")
                                          .arg(esteet.join(QStringLiteral("\n- "))));
                            return;
                        }

                        QJsonArray tositteet;
                        QStringList varoitukset;
                        for(const auto& m : muuttuvat) {
                            tositteet.append(tositeJson(m));
                            for(const QString& w : m->varoitukset())
                                varoitukset << QStringLiteral("%1: %2").arg(m->tunnus(), w);
                        }
                        QJsonObject tulos;
                        tulos.insert("kohdistuksia", static_cast<int>(kohdistukset.size()));
                        tulos.insert("muuttuvia_tositteita", static_cast<int>(muuttuvat.size()));
                        tulos.insert("tositteet", tositteet);
                        if( !ennallaan.isEmpty())
                            tulos.insert("ennallaan", ennallaan);

                        if( kuivaharjoitus) {
                            tulos.insert("kuivaharjoitus", true);
                            tulos.insert("tallennettu", false);
                            tulos.insert("ohje", kuivaharjoitusOhje(QStringLiteral("erat_kohdista")));
                            op->lopeta(McpTulos::ok(tulos));
                            return;
                        }

                        McpVahvistus v = perusVahvistus(
                            QObject::tr("Vahvista tase-erien kohdistus (MCP)"),
                            QObject::tr("<b>Tekoälyavustaja pyytää kohdistamaan vientejä tase-eriin %1 tositteella.</b><br>"
                                        "Tositteet tallennetaan yksi kerrallaan. %2")
                                .arg(muuttuvat.size()).arg(QObject::tr(VARMUUSKOPIO_HUOM)),
                            QObject::tr("Tallenna kohdistukset"));
                        QStringList tunnukset;
                        for(const auto& m : muuttuvat) {
                            tunnukset << m->tunnus();
                            m->lisaaVahvistukseen(v);
                        }
                        v.tiedot.append(qMakePair(QObject::tr("Tositteet"), tunnukset.join(", ")));
                        v.varoitukset = varoitukset;
                        vahvistaJaTallenna(op, muuttuvat, v, QStringLiteral("erat_kohdista"), tulos);
                    });
            });
        });
    }
};

} // namespace

void rekisteroiKorjausTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new TositeKorjaaTyokalu);
    lista.append(new KorjaustositeLuoTyokalu);
    lista.append(new EratKohdistaTyokalu);
}
