/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Tositteen muokkausapuri MCP:n kirjoittaville työkaluille (ks. tositemuokkaus.h).
 *
 * Lataus -> tallennus -kierroksen säilyvyys (selvitetty model/tosite.cpp, tositeviennit.cpp,
 * tositevienti.cpp ja sqlite/routes/tositeroute.cpp):
 *  - Tosite::lataa(map) ottaa datasta pois viennit, loki, rivit, lasku ja liitteet; muu data
 *    (kumppani, info, sarja, tunniste, laskupvm, erapvm, viite, kierto, json-kentät …) jää
 *    sellaisenaan ja lähetetään takaisin. rivit ja lasku palautetaan tallennettava():ssa.
 *  - Liitteet: PUT ei poista liitteitä (SQLite kiinnittää vain "liita"-listan, joka on
 *    ladatulla tositteella tyhjä). Loki: palvelin lisää uuden lokirivin itse.
 *  - Viennit: TositeViennit::tallennettavat() siivoaa nollakentät ja JÄTTÄÄ POIS viennit,
 *    joilla debet = kredit = 0 (ellei erää+tyyppiä). Tämä tunnistetaan vientiErot():ssa
 *    poistuvana vientinä ja estetään, jos poistoa ei pyydetty.
 *  - Tosite::tallennettava() poistaa tositteen kumppanin tyypeiltä < MENO tai >= SIIRTO ja
 *    lisää sen vienneistä, jos kaikilla on sama; täyttää tyhjän otsikon ensimmäisen viennin
 *    selitteellä. Nämä tunnistetaan sailyvyys():ssä (kumppanin katoaminen estää tallennuksen).
 *  - Tosite::tallenna() kopioi tyhjiin selitteisiin otsikon asetaVienti():llä, mikä ajaisi
 *    ALV-automatiikan (paivitaAalv) -> selitteet täytetään täällä etukäteen.
 *  - Tunniste säilyy, jos tilikausi ja sarja pysyvät (SQLite: lisaaTaiPaivita); päivän
 *    siirto toiselle kaudelle antaa uuden tunnisteen (varoitus).
 */

#include "mcp/tositemuokkaus.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"

#include "model/tosite.h"
#include "model/tositeviennit.h"
#include "model/eramap.h"

#include "db/kirjanpito.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tilikausimodel.h"
#include "db/tositetyyppimodel.h"
#include "db/kohdennusmodel.h"
#include "db/kohdennus.h"
#include "db/yhteysmodel.h"
#include "alv/alvilmoitustenmodel.h"
#include "liite/liitteetmodel.h"
#include "db/kpkysely.h"
#include "kitsas.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonValue>
#include <QObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>
#include <algorithm>
#include <cmath>

namespace {

/** Viennin kentät, joiden muutokset näytetään käyttäjälle (muut eivät saa muuttua) */
const QStringList NAYTETTAVAT_KENTAT = {
    QStringLiteral("id"), QStringLiteral("pvm"), QStringLiteral("tili"), QStringLiteral("debet"),
    QStringLiteral("kredit"), QStringLiteral("kohdennus"), QStringLiteral("alvkoodi"),
    QStringLiteral("alvprosentti"), QStringLiteral("era"), QStringLiteral("selite"),
    QStringLiteral("kumppani")
};

bool tyhja(const QJsonValue& v)
{
    switch (v.type()) {
    case QJsonValue::Null:
    case QJsonValue::Undefined:
        return true;
    case QJsonValue::Bool:
        return !v.toBool();
    case QJsonValue::Double:
        return std::fabs(v.toDouble()) < 1e-9;
    case QJsonValue::String: {
        const QString s = v.toString();
        return s.isEmpty() || s == QLatin1String("0") || s == QLatin1String("0.00");
    }
    case QJsonValue::Array:
        return v.toArray().isEmpty();
    case QJsonValue::Object:
        return v.toObject().isEmpty();
    }
    return false;
}

/** Lempeä vertailu: tyhjät arvot samoja, luku ja numeerinen merkkijono samoja */
bool samaArvo(const QJsonValue& a, const QJsonValue& b)
{
    if( tyhja(a) && tyhja(b))
        return true;
    if( a.isObject() && b.isObject()) {
        const QJsonObject ao = a.toObject();
        const QJsonObject bo = b.toObject();
        QStringList avaimet = ao.keys();
        for(const QString& k : bo.keys())
            if( !avaimet.contains(k)) avaimet.append(k);
        for(const QString& k : avaimet)
            if( !samaArvo(ao.value(k), bo.value(k)))
                return false;
        return true;
    }
    if( a.isArray() && b.isArray()) {
        const QJsonArray aa = a.toArray();
        const QJsonArray ba = b.toArray();
        if( aa.size() != ba.size())
            return false;
        for(int i = 0; i < aa.size(); i++)
            if( !samaArvo(aa.at(i), ba.at(i)))
                return false;
        return true;
    }
    const bool aSkalaari = a.isDouble() || a.isString() || a.isBool();
    const bool bSkalaari = b.isDouble() || b.isString() || b.isBool();
    if( !aSkalaari || !bSkalaari)
        return false;
    if( a.isDouble() || b.isDouble()) {
        bool aok = true, bok = true;
        const double da = a.isDouble() ? a.toDouble() : a.toVariant().toString().toDouble(&aok);
        const double db = b.isDouble() ? b.toDouble() : b.toVariant().toString().toDouble(&bok);
        if( aok && bok)
            return std::fabs(da - db) < 1e-6;
    }
    return a.toVariant().toString() == b.toVariant().toString();
}

QJsonValue jv(const QVariant& v)
{
    return QJsonValue::fromVariant(v);
}

QString lyhyt(const QVariant& v)
{
    QString s = v.typeId() == QMetaType::QVariantMap || v.typeId() == QMetaType::QVariantList
                    ? QString::fromUtf8(QJsonDocument::fromVariant(v).toJson(QJsonDocument::Compact))
                    : v.toString();
    if( s.length() > 80)
        s = s.left(77) + QStringLiteral("...");
    return s.isEmpty() ? QStringLiteral("(tyhjä)") : s;
}

QString pvmTeksti(const QDate& pvm)
{
    return pvm.isValid() ? pvm.toString(QStringLiteral("dd.MM.yyyy")) : QString();
}

QString tiliTeksti(int tili)
{
    if( !tili) return QString();
    const QString nimi = McpApu::tilinNimi(tili);
    return nimi.isEmpty() ? QString::number(tili) : QStringLiteral("%1 %2").arg(tili).arg(nimi);
}

QString rahaTeksti(qlonglong sentit)
{
    return sentit ? McpVahvistusDialogi::euroa(sentit) : QString();
}

QString eraTeksti(const TositeVienti& v)
{
    const int era = v.eraId();
    if( era == 0) return QString();
    if( era == Kitsas::UUSI_ERA) return QObject::tr("uusi erä");
    if( v.id() && era == v.id()) return QObject::tr("oma erä %1").arg(era);
    return QString::number(era);
}

QString alvTeksti(const TositeVienti& v)
{
    if( !v.alvKoodi()) return QString();
    return QStringLiteral("%1 / %2 %").arg(v.alvKoodi()).arg(v.alvProsentti(), 0, 'f', 2);
}

QString kohdennusTeksti(int kohdennus)
{
    return kohdennus ? McpApu::kohdennuksenNimi(kohdennus) : QString();
}

/** Viennin merkkausten nimet pilkulla erotettuna (merkkaukset = kohdennusten id:t) */
QString merkkauksetTeksti(const TositeVienti& v)
{
    QStringList nimet;
    for(const auto& m : v.merkkaukset()) {
        const QString nimi = McpApu::kohdennuksenNimi(m.toInt());
        nimet << (nimi.isEmpty() ? QString::number(m.toInt()) : nimi);
    }
    return nimet.join(QStringLiteral(", "));
}

/** Kohdennus-sarakkeen teksti: kohdennus ja merkkaukset (#merkkaus) */
QString kohdennusSarake(const TositeVienti& v)
{
    QString teksti = kohdennusTeksti(v.kohdennus());
    const QString merkkaukset = merkkauksetTeksti(v);
    if( !merkkaukset.isEmpty()) {
        if( !teksti.isEmpty()) teksti += QLatin1Char(' ');
        teksti += QStringLiteral("#") + merkkaukset;
    }
    return teksti;
}

qlonglong prosenttiSadasosina(double p)
{
    return qRound64(p * 100.0);
}

/** Kumppanin tunniste vertailuun: "id:N" tai "nimi:X" tai tyhjä */
QString kumppaniAvain(const QVariant& kumppani)
{
    if( kumppani.typeId() == QMetaType::QVariantMap) {
        const QVariantMap map = kumppani.toMap();
        if( map.value("id").toInt())
            return QStringLiteral("id:%1").arg(map.value("id").toInt());
        if( !map.value("nimi").toString().isEmpty())
            return QStringLiteral("nimi:%1").arg(map.value("nimi").toString());
        return QString();
    }
    const QString s = kumppani.toString();
    return s.isEmpty() ? QString() : QStringLiteral("nimi:%1").arg(s);
}

QString kumppaniNimi(const QVariant& kumppani)
{
    if( kumppani.typeId() == QMetaType::QVariantMap) {
        const QVariantMap map = kumppani.toMap();
        return map.value("nimi").toString().isEmpty() ? QString::number(map.value("id").toInt())
                                                      : map.value("nimi").toString();
    }
    return kumppani.toString();
}

/** Vertaa kahta vientiä: näytettävät kentät -> kentat, muut -> muut */
void vertaaVienteja(const TositeVienti& a, const TositeVienti& b, QStringList& kentat, QStringList& muut)
{
    if( a.pvm() != b.pvm()) kentat << QStringLiteral("pvm");
    if( a.tili() != b.tili()) kentat << QStringLiteral("tili");
    if( a.debetSnt() != b.debetSnt()) kentat << QStringLiteral("debet");
    if( a.kreditSnt() != b.kreditSnt()) kentat << QStringLiteral("kredit");
    if( a.kohdennus() != b.kohdennus()) kentat << QStringLiteral("kohdennus");
    if( a.alvKoodi() != b.alvKoodi()) kentat << QStringLiteral("alvkoodi");
    if( prosenttiSadasosina(a.alvProsentti()) != prosenttiSadasosina(b.alvProsentti())) kentat << QStringLiteral("alvprosentti");
    if( a.eraId() != b.eraId()) kentat << QStringLiteral("era");
    if( a.selite() != b.selite()) kentat << QStringLiteral("selite");
    if( kumppaniAvain(a.value("kumppani")) != kumppaniAvain(b.value("kumppani"))) kentat << QStringLiteral("kumppani");

    TositeVienti as(a);
    TositeVienti bs(b);
    as.siivoa();
    bs.siivoa();
    QStringList avaimet = as.keys();
    for(const QString& k : bs.keys())
        if( !avaimet.contains(k)) avaimet.append(k);
    for(const QString& k : avaimet) {
        if( NAYTETTAVAT_KENTAT.contains(k))
            continue;
        if( !samaArvo(jv(as.value(k)), jv(bs.value(k))))
            muut << k;
    }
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

/** Tositteen erätietojen laskennalliset kentät (saldo, tunniste…) pois vertailusta */
QVariantMap normalisoiVertailuun(QVariantMap tosite)
{
    QVariantList viennit = tosite.value("viennit").toList();
    for(int i = 0; i < viennit.size(); i++) {
        QVariantMap v = viennit.at(i).toMap();
        if( v.contains("era")) {
            const int era = v.value("era").toMap().value("id").toInt();
            if( era) v.insert("era", QVariantMap{{"id", era}});
            else v.remove("era");
        }
        viennit[i] = v;
    }
    tosite.insert("viennit", viennit);
    return tosite;
}

bool lukittuPvm(const QDate& pvm)
{
    const QDate paatetty = kp()->tilitpaatetty();
    return paatetty.isValid() && pvm.isValid() && pvm <= paatetty;
}

bool kirjanpidonUlkopuolella(const QDate& pvm)
{
    return pvm < kp()->tilikaudet()->kirjanpitoAlkaa() || pvm > kp()->tilikaudet()->kirjanpitoLoppuu();
}

} // namespace

// ---------------------------------------------------------------------------
// Luonti ja elinkaari
// ---------------------------------------------------------------------------

TositeMuokkaus::TositeMuokkaus()
    : tosite_(new Tosite(nullptr)),
      vaihtui_(std::make_shared<bool>(false))
{
    std::shared_ptr<bool> vaihtui = vaihtui_;
    QObject::connect(kp(), &Kirjanpito::tietokantaVaihtui, tosite_, [vaihtui] { *vaihtui = true; });
    muistaKirjanpito();
}

TositeMuokkaus::~TositeMuokkaus()
{
    if( tosite_)
        tosite_->deleteLater();
}

void TositeMuokkaus::muistaKirjanpito()
{
    yhteys_ = kp()->yhteysModel();
    kirjanpito_ = kp()->asetukset()->nimi();
    pilvi_ = kp()->onkoPilvessa();
}

bool TositeMuokkaus::samaKirjanpito() const
{
    return !*vaihtui_ && kp()->yhteysModel() && kp()->yhteysModel() == yhteys_
           && kp()->asetukset()->nimi() == kirjanpito_
           && kp()->onkoPilvessa() == pilvi_;
}

void TositeMuokkaus::lataa(int tositeId, Latausvalmis valmis)
{
    if( tositeId <= 0) {
        valmis(nullptr, QObject::tr("Virheellinen tositteen id %1.").arg(tositeId));
        return;
    }
    // Kirjanpito muistetaan jo ennen hakua (konstruktorissa), jotta vaihto huomataan
    Ptr m(new TositeMuokkaus);
    McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(tositeId), McpKutsu::Attribuutit(),
        [m, tositeId, valmis](const QVariant& vastaus) {
            const QVariantMap map = vastaus.toMap();
            if( map.value("id").toInt() != tositeId) {
                valmis(nullptr, QObject::tr("Tositetta id %1 ei löydy.").arg(tositeId));
                return;
            }
            if( !m->samaKirjanpito()) {
                valmis(nullptr, QObject::tr("Kitsaksessa avattu kirjanpito vaihtui tositetta ladattaessa."));
                return;
            }
            m->alkuperainen_ = map;
            m->alkuperainenTila_ = map.value("tila").toInt();
            m->alkuperainenPvm_ = map.value("pvm").toDate();
            // Sama kuin Tosite::lataa(int) -> lataaData -> lataa(QVariantMap)
            m->tosite_->lataa(map);
            valmis(m, QString());
        },
        [valmis, tositeId](const QString& virhe) {
            valmis(nullptr, QObject::tr("Tositteen %1 lataus epäonnistui: %2").arg(tositeId).arg(virhe));
        });
}

void TositeMuokkaus::lataaMonta(const QList<int>& tositeIdt, MontaLadattu valmis)
{
    if( tositeIdt.isEmpty()) {
        valmis(QList<Ptr>(), QString());
        return;
    }
    struct Tila {
        QList<Ptr> tulos;
        int jaljella = 0;
        bool loppu = false;
    };
    auto tila = std::make_shared<Tila>();
    tila->jaljella = static_cast<int>(tositeIdt.size());
    for(int i = 0; i < tositeIdt.size(); i++)
        tila->tulos.append(nullptr);

    for(int i = 0; i < tositeIdt.size(); i++) {
        lataa(tositeIdt.at(i), [tila, i, valmis](Ptr m, const QString& virhe) {
            if( tila->loppu)
                return;
            if( !m) {
                tila->loppu = true;
                valmis(QList<Ptr>(), virhe);
                return;
            }
            tila->tulos[i] = m;
            if( --tila->jaljella == 0) {
                tila->loppu = true;
                valmis(tila->tulos, QString());
            }
        });
    }
}

TositeMuokkaus::Ptr TositeMuokkaus::uusi(int tyyppi, const QDate& pvm, const QString& otsikko)
{
    Ptr m(new TositeMuokkaus);
    m->uusi_ = true;
    m->alkuperainenTila_ = Tosite::KIRJANPIDOSSA;
    m->alkuperainenPvm_ = pvm;
    m->tosite_->asetaTyyppi(tyyppi);
    m->tosite_->setData(Tosite::PVM, pvm);
    m->tosite_->asetaOtsikko(otsikko);
    m->tosite_->asetaSarja(kp()->tositeTyypit()->sarja(tyyppi));
    return m;
}

// ---------------------------------------------------------------------------
// Tiedot
// ---------------------------------------------------------------------------

int TositeMuokkaus::id() const { return tosite_->id(); }
int TositeMuokkaus::tyyppi() const { return tosite_->tyyppi(); }
QDate TositeMuokkaus::pvm() const { return tosite_->pvm(); }
QString TositeMuokkaus::otsikko() const { return tosite_->otsikko(); }

QList<TositeVienti> TositeMuokkaus::alkuperaisetViennit() const
{
    QList<TositeVienti> lista;
    for(const auto& v : alkuperainen_.value("viennit").toList())
        lista.append(TositeVienti(v.toMap()));
    return lista;
}

QList<TositeVienti> TositeMuokkaus::viennit() const
{
    return tosite_->viennit()->viennit();
}

QString TositeMuokkaus::tunnus() const
{
    if( uusi_)
        return QObject::tr("uusi tosite");
    const int tunniste = alkuperainen_.value("tunniste").toInt();
    const QString tunnus = kp()->tositeTunnus(tunniste, alkuperainenPvm_, alkuperainen_.value("sarja").toString());
    return tunnus.isEmpty() ? QObject::tr("id %1").arg(alkuperainen_.value("id").toInt()) : tunnus;
}

bool TositeMuokkaus::onkoLasku() const
{
    const int t = tosite_->tyyppi();
    return !tosite_->constLasku().data().isEmpty()
           || (t >= TositeTyyppi::MYYNTILASKU && t <= TositeTyyppi::MAKSUMUISTUTUS);
}

// ---------------------------------------------------------------------------
// Muutokset
// ---------------------------------------------------------------------------

void TositeMuokkaus::asetaPvm(const QDate& pvm, bool siirraViennit)
{
    const QDate vanha = tosite_->pvm();
    if( vanha == pvm)
        return;
    if( siirraViennit) {
        // Kuten Tosite::asetaPvm, mutta mallin resetillä (ei asetaVienti -> ei ALV-automatiikkaa)
        QList<TositeVienti> lista = viennit();
        for(auto& v : lista)
            if( v.pvm() == vanha)
                v.setPvm(pvm);
        tosite_->viennit()->asetaViennit(lista);
    }
    tosite_->setData(Tosite::PVM, pvm);
    pvmMuutettu_ = true;
}

void TositeMuokkaus::asetaOtsikko(const QString& otsikko)
{
    tosite_->asetaOtsikko(otsikko);
    otsikkoMuutettu_ = true;
    taytaSelitteet();
}

void TositeMuokkaus::asetaViennit(const QList<TositeVienti>& lista)
{
    // Pois jätetyt alkuperäiset viennit ovat tarkoituksellisia poistoja; muut katoamiset
    // (esim. nollasummaiset viennit, jotka tallennettavat() pudottaa) estetään esteet():ssä.
    QSet<int> mukana;
    for(const auto& v : lista)
        if( v.id()) mukana.insert(v.id());
    poistettavat_.clear();
    for(const auto& v : alkuperaisetViennit())
        if( v.id() && !mukana.contains(v.id()))
            poistettavat_.insert(v.id());

    tosite_->viennit()->asetaViennit(lista);
    taytaSelitteet();
}

void TositeMuokkaus::taytaSelitteet()
{
    // Tosite::tallenna (#1348) kopioi otsikon tyhjiin selitteisiin asetaVienti():llä;
    // tehdään se tässä etukäteen, jotta tallenna() ei koske malliin.
    const QString otsikko = tosite_->otsikko();
    if( otsikko.isEmpty())
        return;
    QList<TositeVienti> lista = viennit();
    bool muuttui = false;
    for(auto& v : lista) {
        if( v.selite().isEmpty()) {
            v.setSelite(otsikko);
            muuttui = true;
        }
    }
    if( muuttui)
        tosite_->viennit()->asetaViennit(lista);
}

// ---------------------------------------------------------------------------
// Tarkastus
// ---------------------------------------------------------------------------

QVariantMap TositeMuokkaus::tallennettava() const
{
    return tosite_->tallennettava();
}

QList<TositeMuokkaus::VientiEro> TositeMuokkaus::vientiErot() const
{
    QList<VientiEro> erot;
    const QList<TositeVienti> ennen = alkuperaisetViennit();
    const QVariantList jalkeen = tallennettava().value("viennit").toList();

    QMap<int, TositeVienti> ennenIdlla;
    for(const auto& v : ennen)
        if( v.id()) ennenIdlla.insert(v.id(), v);

    QSet<int> loydetyt;
    for(const auto& item : jalkeen) {
        const TositeVienti j(item.toMap());
        VientiEro ero;
        ero.vientiId = j.id();
        ero.jalkeen = j;
        if( j.id() && ennenIdlla.contains(j.id())) {
            loydetyt.insert(j.id());
            ero.ennen = ennenIdlla.value(j.id());
            vertaaVienteja(ero.ennen, j, ero.kentat, ero.odottamattomat);
            // Erikseen sallitut kentät (salliKentanMuutos) näytetään muutoksina
            for(int k = static_cast<int>(ero.odottamattomat.size()) - 1; k >= 0; k--) {
                if( sallitutKentat_.contains(ero.odottamattomat.at(k)))
                    ero.kentat << ero.odottamattomat.takeAt(k);
            }
            ero.laji = (ero.kentat.isEmpty() && ero.odottamattomat.isEmpty()) ? VientiEro::Ennallaan : VientiEro::Muutetaan;
        } else {
            ero.laji = VientiEro::Lisataan;
            if( j.id())
                ero.odottamattomat << QStringLiteral("id");    // id, jota tositteella ei ollut
        }
        erot.append(ero);
    }
    for(const auto& v : ennen) {
        if( v.id() && loydetyt.contains(v.id()))
            continue;
        VientiEro ero;
        ero.laji = VientiEro::Poistetaan;
        ero.vientiId = v.id();
        ero.ennen = v;
        erot.append(ero);
    }
    return erot;
}

bool TositeMuokkaus::onkoMuutoksia() const
{
    if( uusi_)
        return true;
    for(const auto& ero : vientiErot())
        if( ero.laji != VientiEro::Ennallaan)
            return true;
    if( tosite_->pvm() != alkuperainenPvm_)
        return true;
    if( tosite_->otsikko() != alkuperainen_.value("otsikko").toString())
        return true;
    return false;
}

qlonglong TositeMuokkaus::debetSnt() const
{
    qlonglong summa = 0;
    for(const auto& v : viennit())
        summa += v.debetEuro().cents();
    return summa;
}

qlonglong TositeMuokkaus::kreditSnt() const
{
    qlonglong summa = 0;
    for(const auto& v : viennit())
        summa += v.kreditEuro().cents();
    return summa;
}

void TositeMuokkaus::sailyvyys(QStringList& esteet, QStringList& varoitukset) const
{
    if( uusi_)
        return;
    const QVariantMap a = alkuperainen_;
    const QVariantMap b = tallennettava();

    QSet<QString> ohita{ QStringLiteral("viennit"), QStringLiteral("loki"),
                         QStringLiteral("liitteet"), QStringLiteral("liita") };
    if( pvmMuutettu_) ohita.insert(QStringLiteral("pvm"));

    QStringList avaimet = a.keys();
    for(const QString& k : b.keys())
        if( !avaimet.contains(k)) avaimet.append(k);

    for(const QString& k : avaimet) {
        if( ohita.contains(k))
            continue;
        const QVariant av = a.value(k);
        const QVariant bv = b.value(k);

        if( k == QLatin1String("otsikko")) {
            if( av.toString() == bv.toString())
                continue;
            if( otsikkoMuutettu_ && bv.toString() == tosite_->otsikko())
                continue;
            if( av.toString().isEmpty())
                varoitukset << QObject::tr("Tositteella ei ole otsikkoa; Kitsas tallentaa otsikoksi ensimmäisen viennin selitteen \"%1\".").arg(bv.toString());
            else
                esteet << QObject::tr("Tositteen otsikko muuttuisi odottamatta (\"%1\" -> \"%2\").").arg(av.toString(), bv.toString());
            continue;
        }
        if( k == QLatin1String("kumppani")) {
            const QString ak = kumppaniAvain(av);
            const QString bk = kumppaniAvain(bv);
            if( ak == bk)
                continue;
            const int tt = tosite_->tyyppi();
            if( johdettuKumppani_ && (tt < TositeTyyppi::MENO || tt >= TositeTyyppi::SIIRTO)) {
                // Tositteen kumppani johdetaan vienneistä (Tosite::tallennettava), kuten käyttöliittymässä
                varoitukset << QObject::tr("Tositteen kumppani johdetaan vienneistä: \"%1\" -> \"%2\".")
                                   .arg(ak.isEmpty() ? QObject::tr("ei kumppania") : kumppaniNimi(av),
                                        bk.isEmpty() ? QObject::tr("ei kumppania") : kumppaniNimi(bv));
                continue;
            }
            if( !ak.isEmpty() && bk.isEmpty())
                esteet << QObject::tr("Tositteen kumppani \"%1\" katoaisi tallennettaessa (Kitsaksen Tosite-luokka ei tallenna "
                                      "tositetason kumppania tälle tositetyypille). Korjaa tosite Kitsaksessa.").arg(kumppaniNimi(av));
            else if( ak.isEmpty())
                varoitukset << QObject::tr("Tositteelle tallentuu kumppani \"%1\", koska kaikilla vienneillä on sama kumppani.").arg(kumppaniNimi(bv));
            else
                esteet << QObject::tr("Tositteen kumppani muuttuisi (\"%1\" -> \"%2\").").arg(kumppaniNimi(av), kumppaniNimi(bv));
            continue;
        }
        if( k == QLatin1String("rivit")) {
            const int an = static_cast<int>(av.toList().size());
            const int bn = static_cast<int>(bv.toList().size());
            if( an != bn)
                esteet << QObject::tr("Tositteen laskurivien määrä muuttuisi tallennettaessa (%1 -> %2).").arg(an).arg(bn);
            else if( !samaArvo(jv(av), jv(bv)))
                varoitukset << QObject::tr("Kitsas normalisoi laskurivien tietoja tallennettaessa (sama kuin käyttöliittymässä).");
            continue;
        }
        if( !samaArvo(jv(av), jv(bv)))
            esteet << QObject::tr("Tositteen kenttä \"%1\" muuttuisi odottamatta (%2 -> %3).").arg(k, lyhyt(av), lyhyt(bv));
    }
}

QStringList TositeMuokkaus::esteet() const
{
    QStringList e;
    const int tyyppi = tosite_->tyyppi();
    const QDate paatetty = kp()->tilitpaatetty();
    const QString paatettyTeksti = paatetty.isValid() ? pvmTeksti(paatetty) : QString();

    if( !uusi_) {
        if( alkuperainenTila_ == Tosite::POISTETTU)
            e << QObject::tr("Tosite on poistettu; poistettua tositetta ei voi korjata.");
        else if( alkuperainenTila_ == Tosite::MALLIPOHJA)
            e << QObject::tr("Tosite on mallipohja; mallipohjia ei korjata MCP:n kautta.");
        if( lukittuPvm(alkuperainenPvm_))
            e << QObject::tr("Tositteen päivä %1 on lukitulla kaudella (tilit päätetty %2). Lukitun kauden tositteisiin ei saa koskea.")
                     .arg(pvmTeksti(alkuperainenPvm_), paatettyTeksti);
    }
    if( tyyppi == TositeTyyppi::TILINAVAUS)
        e << QObject::tr("Tilinavausta ei korjata MCP:n kautta; käytä Kitsaksen tilinavausnäkymää.");
    else if( tyyppi == TositeTyyppi::ALVLASKELMA)
        e << QObject::tr("ALV-laskelmaa ei korjata MCP:n kautta.");
    else if( tyyppi == TositeTyyppi::LIITETIETO)
        e << QObject::tr("Liitetietotositteella ei ole vientejä.");

    const QDate pvm = tosite_->pvm();
    if( !pvm.isValid())
        e << QObject::tr("Tositteen päivämäärä puuttuu.");
    else if( kirjanpidonUlkopuolella(pvm))
        e << QObject::tr("Päivälle %1 ei ole tilikautta kirjanpidossa.").arg(pvmTeksti(pvm));
    else if( lukittuPvm(pvm))
        e << QObject::tr("Päivä %1 on lukitulla kaudella (tilit päätetty %2).").arg(pvmTeksti(pvm), paatettyTeksti);

    for(const auto& v : alkuperaisetViennit()) {
        if( lukittuPvm(v.pvm())) {
            e << QObject::tr("Tositteella on vienti (id %1) lukitulla kaudella %2. Lukitun kauden tositteisiin ei saa koskea.")
                     .arg(v.id()).arg(pvmTeksti(v.pvm()));
            break;
        }
    }

    const QList<TositeVienti> nykyiset = viennit();
    if( nykyiset.isEmpty() && tyyppi != TositeTyyppi::LIITETIETO)
        e << QObject::tr("Tositteella ei olisi yhtään vientiä.");

    // Luonnoksen keskeneräiset (tilittömät) viennit, jotka säilyvät ennallaan (salliKeskeneraisetEnnallaan)
    QMap<int, int> alkuperaisetTilit;
    if( keskeneraisetEnnallaan_ && !uusi_ && alkuperainenTila_ < Tosite::KIRJANPIDOSSA) {
        for(const auto& v : alkuperaisetViennit())
            if( v.id()) alkuperaisetTilit.insert(v.id(), v.tili());
    }

    qlonglong debet = 0, kredit = 0;
    for(int i = 0; i < nykyiset.size(); i++) {
        const TositeVienti& v = nykyiset.at(i);
        const QString kuka = v.id() ? QObject::tr("Vienti %1").arg(v.id()) : QObject::tr("Uusi vienti (rivi %1)").arg(i + 1);
        debet += v.debetEuro().cents();
        kredit += v.kreditEuro().cents();

        if( !v.pvm().isValid())
            e << QObject::tr("%1: päivämäärä puuttuu.").arg(kuka);
        else if( kirjanpidonUlkopuolella(v.pvm()))
            e << QObject::tr("%1: päivälle %2 ei ole tilikautta.").arg(kuka, pvmTeksti(v.pvm()));
        else if( lukittuPvm(v.pvm()))
            e << QObject::tr("%1: päivä %2 on lukitulla kaudella.").arg(kuka, pvmTeksti(v.pvm()));

        Tili* tili = kp()->tilit()->tili(v.tili());
        const bool keskenerainenEnnallaan = v.id() && alkuperaisetTilit.contains(v.id())
                                            && alkuperaisetTilit.value(v.id()) == v.tili();
        if( !tili && (v.debetEuro() || v.kreditEuro()) && !keskenerainenEnnallaan)
            e << QObject::tr("%1: tiliä %2 ei ole tilikartassa.").arg(kuka).arg(v.tili());

        // Tosite::tallenna kutsuisi tyhjälle selitteelle asetaVienti():tä, joka tyypittömällä
        // viennillä ajaa ALV-automatiikan (paivitaAalv) -> estetään
        if( v.selite().isEmpty() && !v.tyyppi())
            e << QObject::tr("%1: selite puuttuu ja tositteella ei ole otsikkoa.").arg(kuka);

        // Samat ehdot kuin Tosite::tallenna():n varoitusikkunoissa
        if( v.pvm().isValid() && !kp()->onkoAlvVelvollinen(v.pvm())
            && (v.alvKoodi() != AlvKoodi::EIALV || v.alvProsentti() > 1e-5))
            e << QObject::tr("%1: kirjanpito ei ole arvonlisäverovelvollinen päivänä %2, mutta viennillä on ALV-koodi.")
                     .arg(kuka, pvmTeksti(v.pvm()));
        if( tili && v.eraId() && !tili->eritellaankoTase()
            && !tili->onko(TiliLaji::KOHDENTAMATONALVVELKA) && !tili->onko(TiliLaji::KOHDENTAMATONALVSAATAVA))
            e << QObject::tr("%1: tilillä %2 ei ole tase-erittelyä, joten viennillä ei voi olla tase-erää.").arg(kuka).arg(tili->numero());
        if( tili && v.eraId() < EraMap::Uusi && !tili->onko(TiliLaji::MYYNTISAATAVA))
            e << QObject::tr("%1: asiakas- tai huoneistokohtaisia eriä voi käyttää vain myyntisaamisilla.").arg(kuka);
    }
    if( debet != kredit)
        e << QObject::tr("Debet (%1) ja kredit (%2) eivät täsmää; erotus %3.")
                 .arg(McpVahvistusDialogi::euroa(debet), McpVahvistusDialogi::euroa(kredit),
                      McpVahvistusDialogi::euroa(debet - kredit));

    // Muuttuvien vientien tarkistukset
    const QList<VientiEro> erot = vientiErot();
    QSet<QString> alvNeutraalit{ QStringLiteral("era"), QStringLiteral("selite") };
    alvNeutraalit.unite(alvNeutraalitLisa_);     // salliAlvNeutraaliMuutos (esim. kohdennus, merkkaukset)
    for(const auto& ero : erot) {
        if( ero.laji == VientiEro::Ennallaan)
            continue;
        const QString kuka = ero.vientiId ? QObject::tr("Vienti %1").arg(ero.vientiId) : QObject::tr("Uusi vienti");

        if( !ero.odottamattomat.isEmpty())
            e << QObject::tr("%1: kentät %2 muuttuisivat odottamatta tallennettaessa.").arg(kuka, ero.odottamattomat.join(", "));

        if( ero.laji == VientiEro::Poistetaan && !poistettavat_.contains(ero.vientiId))
            e << QObject::tr("%1 katoaisi tallennettaessa (debet ja kredit 0), vaikka sen poistoa ei pyydetty.").arg(kuka);

        if( ero.laji != VientiEro::Lisataan) {
            if( lukittuPvm(ero.ennen.pvm()))
                e << QObject::tr("%1 on lukitulla kaudella.").arg(kuka);
        }
        // ALV-ilmoituksen jo kattamat viennit: vain erän tai selitteen muutos sallitaan
        bool vainNeutraali = ero.laji == VientiEro::Muutetaan;
        for(const QString& k : ero.kentat)
            if( !alvNeutraalit.contains(k)) vainNeutraali = false;
        if( !vainNeutraali) {
            const bool ennenAlv = ero.laji != VientiEro::Lisataan && ero.ennen.alvKoodi()
                                  && kp()->alvIlmoitukset()->onkoIlmoitettu(ero.ennen.pvm());
            const bool jalkeenAlv = ero.laji != VientiEro::Poistetaan && ero.jalkeen.alvKoodi()
                                    && kp()->alvIlmoitukset()->onkoIlmoitettu(ero.jalkeen.pvm());
            if( ennenAlv || jalkeenAlv)
                e << QObject::tr("%1: ALV-ilmoitus on jo annettu kaudelta, jolle ALV-koodillinen vienti kuuluu.").arg(kuka);
        }
        if( ero.laji != VientiEro::Poistetaan) {
            const int kohdennus = ero.jalkeen.kohdennus();
            if( kohdennus) {
                const Kohdennus k = kp()->kohdennukset()->kohdennus(kohdennus);
                if( k.id() != kohdennus)
                    e << QObject::tr("%1: kohdennusta %2 ei ole.").arg(kuka).arg(kohdennus);
                else if( k.tyyppi() == Kohdennus::MERKKAUS)
                    e << QObject::tr("%1: %2 on merkkaus, ei kohdennus.").arg(kuka, k.nimi());
            }
            // Muuttuneet merkkaukset: jokaisen pitää olla olemassa oleva merkkaus
            if( ero.kentat.contains(QStringLiteral("merkkaukset"))) {
                for(const auto& mv : ero.jalkeen.merkkaukset()) {
                    const int mid = mv.toInt();
                    const Kohdennus k = kp()->kohdennukset()->kohdennus(mid);
                    if( mid <= 0 || k.id() != mid)
                        e << QObject::tr("%1: merkkausta %2 ei ole.").arg(kuka).arg(mv.toString());
                    else if( k.tyyppi() != Kohdennus::MERKKAUS)
                        e << QObject::tr("%1: %2 ei ole merkkaus.").arg(kuka, k.nimi());
                }
            }
        }
    }

    QStringList varoitukset;
    sailyvyys(e, varoitukset);

    e.removeDuplicates();
    return e;
}

QStringList TositeMuokkaus::varoitukset() const
{
    QStringList w;
    QStringList eiKaytossa;
    sailyvyys(eiKaytossa, w);

    if( !uusi_ && alkuperainenTila_ > Tosite::POISTETTU && alkuperainenTila_ < Tosite::KIRJANPIDOSSA)
        w << QObject::tr("Tosite on tilassa \"%1\" (ei kirjanpidossa); tila säilyy ennallaan.").arg(Tosite::tilateksti(alkuperainenTila_));

    if( keskeneraisetEnnallaan_ && !uusi_ && alkuperainenTila_ < Tosite::KIRJANPIDOSSA) {
        for(const auto& v : viennit()) {
            if( !kp()->tilit()->tili(v.tili()) && (v.debetEuro() || v.kreditEuro())) {
                w << QObject::tr("Luonnoksella on edelleen vientejä ilman tiliä (keskeneräisiä rivejä); ne säilyvät ennallaan.");
                break;
            }
        }
    }

    if( onkoLasku()) {
        const QString numero = tosite_->constLasku().data().value("numero").toString();
        w << QObject::tr("Tosite on lasku%1. Vientien muuttaminen ei päivitä laskun rivejä, summaa eikä viitettä; "
                         "lasku ja kirjanpito voivat joutua ristiriitaan, ja laskun maksujen kohdistus voi rikkoutua.")
                 .arg(numero.isEmpty() ? QString() : QStringLiteral(" %1").arg(numero));
    }

    if( !uusi_ && tosite_->pvm().isValid() && alkuperainenPvm_.isValid()
        && kp()->tilikausiPaivalle(tosite_->pvm()).alkaa() != kp()->tilikausiPaivalle(alkuperainenPvm_).alkaa())
        w << QObject::tr("Päivä siirtyy toiselle tilikaudelle, joten tosite saa uuden tositetunnisteen.");

    // Päiväkohtainen täsmäys (Kitsas varoittaa myös käyttöliittymässä)
    QMap<QDate, qlonglong> paivittain;
    for(const auto& v : viennit())
        paivittain[v.pvm()] += v.debetEuro().cents() - v.kreditEuro().cents();
    for(auto it = paivittain.constBegin(); it != paivittain.constEnd(); ++it) {
        if( it.value()) {
            w << QObject::tr("Debet ja kredit eivät täsmää päivänä %1 (erotus %2).")
                     .arg(pvmTeksti(it.key()), McpVahvistusDialogi::euroa(it.value()));
            break;
        }
    }

    for(const auto& ero : vientiErot()) {
        if( ero.laji == VientiEro::Ennallaan)
            continue;
        const QString kuka = ero.vientiId ? QObject::tr("Vienti %1").arg(ero.vientiId) : QObject::tr("Uusi vienti");
        if( ero.laji != VientiEro::Poistetaan) {
            Tili* tili = kp()->tilit()->tili(ero.jalkeen.tili());
            if( tili && tili->tila() == Tili::TILI_PIILOSSA)
                w << QObject::tr("%1: tili %2 on piilotettu (ei käytössä).").arg(kuka).arg(tili->numero());
            if( ero.jalkeen.alvKoodi() && (ero.laji == VientiEro::Lisataan
                                           || ero.kentat.contains(QStringLiteral("alvkoodi"))
                                           || ero.kentat.contains(QStringLiteral("alvprosentti"))
                                           || ero.kentat.contains(QStringLiteral("debet"))
                                           || ero.kentat.contains(QStringLiteral("kredit"))))
                w << QObject::tr("%1: ALV-koodi on vain merkintä; MCP-korjaus ei luo eikä päivitä ALV-vientejä automaattisesti.").arg(kuka);
        }
        // Erän avaava vienti, johon on kohdistettu muita vientejä (esim. maksuja)
        if( ero.laji != VientiEro::Lisataan && ero.vientiId && ero.ennen.eraId() == ero.vientiId) {
            const QVariantMap era = ero.ennen.era();
            if( era.contains("saldo")) {
                const qlonglong saldo = McpApu::sentteina(era.value("saldo"));
                const qlonglong oma = ero.ennen.debetSnt() - ero.ennen.kreditSnt();
                if( saldo != oma)
                    w << QObject::tr("%1 avaa tase-erän, johon on kohdistettu muita vientejä (esim. maksuja); "
                                     "erän avoin saldo on %2.").arg(kuka, McpVahvistusDialogi::euroa(saldo));
            }
        }
    }
    w.removeDuplicates();
    return w;
}

QJsonObject TositeMuokkaus::vientiJson(const TositeVienti& v)
{
    QJsonObject o;
    if( v.id()) o.insert("id", v.id());
    o.insert("pvm", v.pvm().toString(Qt::ISODate));
    o.insert("tili", v.tili());
    o.insert("tili_nimi", McpApu::tilinNimi(v.tili()));
    if( v.debetSnt()) o.insert("debet", McpApu::sentitEuroiksi(v.debetSnt()));
    if( v.kreditSnt()) o.insert("kredit", McpApu::sentitEuroiksi(v.kreditSnt()));
    if( v.kohdennus()) {
        o.insert("kohdennus", v.kohdennus());
        o.insert("kohdennus_nimi", McpApu::kohdennuksenNimi(v.kohdennus()));
    }
    const QVariantList merkkaukset = v.merkkaukset();
    if( !merkkaukset.isEmpty()) {
        QJsonArray mlista;
        for(const auto& m : merkkaukset)
            mlista.append(m.toInt());
        o.insert("merkkaukset", mlista);
    }
    if( v.alvKoodi()) {
        o.insert("alvkoodi", v.alvKoodi());
        o.insert("alvprosentti", McpApu::euro(v.alvProsentti()));
    }
    if( v.eraId()) o.insert("era_id", v.eraId() == Kitsas::UUSI_ERA ? QJsonValue(QStringLiteral("uusi")) : QJsonValue(v.eraId()));
    o.insert("selite", v.selite());
    const QString kumppani = kumppaniAvain(v.value("kumppani"));
    if( !kumppani.isEmpty()) o.insert("kumppani", kumppaniNimi(v.value("kumppani")));
    return o;
}

QJsonArray TositeMuokkaus::erotJson() const
{
    QJsonArray lista;
    for(const auto& ero : vientiErot()) {
        if( ero.laji == VientiEro::Ennallaan)
            continue;
        QJsonObject o;
        o.insert("toiminto", ero.laji == VientiEro::Lisataan ? QStringLiteral("lisataan")
                             : ero.laji == VientiEro::Poistetaan ? QStringLiteral("poistetaan")
                                                                 : QStringLiteral("muutetaan"));
        if( ero.vientiId) o.insert("vienti_id", ero.vientiId);
        if( ero.laji != VientiEro::Lisataan) o.insert("ennen", vientiJson(ero.ennen));
        if( ero.laji != VientiEro::Poistetaan) o.insert("jalkeen", vientiJson(ero.jalkeen));
        if( !ero.kentat.isEmpty()) o.insert("muuttuneet", QJsonArray::fromStringList(ero.kentat));
        lista.append(o);
    }
    return lista;
}

void TositeMuokkaus::lisaaVahvistukseen(McpVahvistus& v) const
{
    if( v.sarakkeet.isEmpty()) {
        v.sarakkeet = QStringList{ QObject::tr("Tosite"), QObject::tr("Vienti"), QObject::tr("Pvm"), QObject::tr("Tili"),
                                   QObject::tr("Debet"), QObject::tr("Kredit"), QObject::tr("Kohdennus"), QObject::tr("ALV"),
                                   QObject::tr("Erä"), QObject::tr("Selite") };
        v.oikealleSarakkeet = QList<int>{ 4, 5 };
    }
    const QString tunnus = this->tunnus();

    // Tositetason muutokset
    const bool pvmMuuttui = !uusi_ && tosite_->pvm() != alkuperainenPvm_;
    const QString vanhaOtsikko = alkuperainen_.value("otsikko").toString();
    const bool otsikkoMuuttui = !uusi_ && tosite_->otsikko() != vanhaOtsikko;
    if( pvmMuuttui || otsikkoMuuttui) {
        v.rivit.append(QStringList{ tunnus, QObject::tr("tosite"),
                                    pvmMuuttui ? QStringLiteral("%1 → %2").arg(pvmTeksti(alkuperainenPvm_), pvmTeksti(tosite_->pvm()))
                                               : pvmTeksti(tosite_->pvm()),
                                    QString(), QString(), QString(), QString(), QString(), QString(),
                                    otsikkoMuuttui ? QObject::tr("Otsikko: %1 → %2").arg(vanhaOtsikko, tosite_->otsikko())
                                                   : QObject::tr("Otsikko: %1").arg(tosite_->otsikko()) });
        v.tyylit.append(McpVahvistus::Muutetaan);
    }

    const QList<VientiEro> erot = vientiErot();
    const bool naytaEnnallaan = erot.size() <= 20;

    auto solut = [](const TositeVienti& t) {
        return QStringList{ pvmTeksti(t.pvm()), tiliTeksti(t.tili()), rahaTeksti(t.debetSnt()), rahaTeksti(t.kreditSnt()),
                            kohdennusSarake(t), alvTeksti(t), eraTeksti(t), t.selite() };
    };
    static const QStringList kenttaJarjestys{ QStringLiteral("pvm"), QStringLiteral("tili"), QStringLiteral("debet"),
                                              QStringLiteral("kredit"), QStringLiteral("kohdennus"), QStringLiteral("alvkoodi"),
                                              QStringLiteral("era"), QStringLiteral("selite") };

    for(const auto& ero : erot) {
        if( ero.laji == VientiEro::Ennallaan && !naytaEnnallaan)
            continue;
        const QString vientiTeksti = ero.vientiId ? QString::number(ero.vientiId) : QObject::tr("uusi");
        QStringList rivi{ tunnus, vientiTeksti };
        McpVahvistus::RivinTyyli tyyli = McpVahvistus::Normaali;
        if( ero.laji == VientiEro::Lisataan) {
            rivi << solut(ero.jalkeen);
            tyyli = McpVahvistus::Lisataan;
        } else if( ero.laji == VientiEro::Poistetaan) {
            rivi << solut(ero.ennen);
            tyyli = McpVahvistus::Poistetaan;
        } else if( ero.laji == VientiEro::Ennallaan) {
            rivi << solut(ero.jalkeen);
        } else {
            const QStringList vanhat = solut(ero.ennen);
            const QStringList uudet = solut(ero.jalkeen);
            for(int i = 0; i < kenttaJarjestys.size(); i++) {
                bool muuttui = ero.kentat.contains(kenttaJarjestys.at(i));
                if( kenttaJarjestys.at(i) == QLatin1String("alvkoodi") && ero.kentat.contains(QStringLiteral("alvprosentti")))
                    muuttui = true;
                if( kenttaJarjestys.at(i) == QLatin1String("kohdennus") && ero.kentat.contains(QStringLiteral("merkkaukset")))
                    muuttui = true;     // merkkaukset näytetään kohdennussarakkeessa
                if( muuttui && vanhat.at(i) != uudet.at(i))
                    rivi << QStringLiteral("%1 → %2").arg(vanhat.at(i).isEmpty() ? QStringLiteral("–") : vanhat.at(i),
                                                         uudet.at(i).isEmpty() ? QStringLiteral("–") : uudet.at(i));
                else
                    rivi << uudet.at(i);
            }
            if( ero.kentat.contains(QStringLiteral("kumppani")))
                rivi.last() += QObject::tr(" (kumppani: %1 → %2)").arg(kumppaniNimi(ero.ennen.value("kumppani")),
                                                                       kumppaniNimi(ero.jalkeen.value("kumppani")));
            for(const QString& k : ero.kentat) {
                if( sallitutKentat_.contains(k) && k != QLatin1String("merkkaukset"))
                    rivi.last() += QStringLiteral(" (%1: %2 → %3)").arg(k, lyhyt(ero.ennen.value(k)), lyhyt(ero.jalkeen.value(k)));
            }
            tyyli = McpVahvistus::Muutetaan;
        }
        v.rivit.append(rivi);
        v.tyylit.append(tyyli);
    }
}

// ---------------------------------------------------------------------------
// Tallennus
// ---------------------------------------------------------------------------

void TositeMuokkaus::tallenna(Tallennusvalmis valmis, int aikarajaMs)
{
    if( !samaKirjanpito()) {
        valmis(Tallennettu(), QObject::tr("Kitsaksessa avattu kirjanpito on vaihtunut; tositetta ei tallennettu."));
        return;
    }
    const QStringList esteet = this->esteet();
    if( !esteet.isEmpty()) {
        valmis(Tallennettu(), QObject::tr("Tositetta ei tallennettu:\n- %1").arg(esteet.join(QStringLiteral("\n- "))));
        return;
    }
    // Uudella tositteella alkuperainenTila_ = KIRJANPIDOSSA, ellei asetaUudenTila() muuttanut sitä
    const int tila = alkuperainenTila_;

    struct Odotus {
        bool valmis = false;
        QList<QMetaObject::Connection> yhteydet;
    };
    auto odotus = std::make_shared<Odotus>();
    auto lopeta = [odotus, valmis](const Tallennettu& tulos, const QString& virhe) {
        if( odotus->valmis)
            return;
        odotus->valmis = true;
        const QList<QMetaObject::Connection> yhteydet = odotus->yhteydet;
        odotus->yhteydet.clear();
        const Tallennusvalmis kutsu = valmis;   // kopio ennen yhteyksien purkua
        for(const auto& y : yhteydet)
            QObject::disconnect(y);
        kutsu(tulos, virhe);
    };

    Tosite* t = tosite_;
    odotus->yhteydet << QObject::connect(t, &Tosite::talletettu, t,
        [lopeta](int id, int tunniste, const QDate& pvm, const QString& sarja, int tila) {
            Tallennettu r;
            r.id = id;
            r.tunniste = tunniste;
            r.pvm = pvm;
            r.sarja = sarja;
            r.tila = tila;
            lopeta(r, QString());
        });
    odotus->yhteydet << QObject::connect(t, &Tosite::tallennusvirhe, t,
        [lopeta](int koodi) {
            lopeta(Tallennettu(), QObject::tr("Kitsas ilmoitti tallennusvirheen (koodi %1). Tositetta ei tallennettu.").arg(koodi));
        });
    odotus->yhteydet << QObject::connect(kp(), &Kirjanpito::tietokantaVaihtui, t,
        [lopeta] {
            lopeta(Tallennettu(), QObject::tr("Kitsaksessa avattu kirjanpito vaihtui kesken tallennuksen; tallennuksen lopputulos on epävarma. "
                                              "Tarkista tosite Kitsaksessa."));
        });
    QTimer::singleShot(aikarajaMs, t, [lopeta, aikarajaMs] {
        lopeta(Tallennettu(), QObject::tr("Tallennus ei valmistunut %1 sekunnissa; lopputulos on epävarma. Tarkista tosite Kitsaksessa.")
                                  .arg(aikarajaMs / 1000));
    });

    qInfo() << "MCP: tallennetaan tosite" << (uusi_ ? QStringLiteral("(uusi)") : QString::number(id()))
            << "tila" << tila << "kirjanpito" << kirjanpito_;
    t->tallenna(tila);
}

// ---------------------------------------------------------------------------
// Staattiset apurit
// ---------------------------------------------------------------------------

qlonglong TositeMuokkaus::sentit(const QVariant& arvo)
{
    return McpApu::sentteina(arvo);
}

bool TositeMuokkaus::samaSisalto(const QVariantMap& a, const QVariantMap& b)
{
    return samaArvo(jv(normalisoiVertailuun(a)), jv(normalisoiVertailuun(b)));
}

QStringList TositeMuokkaus::vertaaTallennettuun(const QVariantMap& odotettu, int odotettuTila,
                                                const QVariantMap& luettu, int alkuperaisiaLiitteita)
{
    QStringList p;
    const int id = luettu.value("id").toInt();
    if( id <= 0) {
        p << QObject::tr("Tallennettua tositetta ei löytynyt takaisin luettaessa.");
        return p;
    }
    if( luettu.value("tila").toInt() != odotettuTila)
        p << QObject::tr("Tila on %1, odotettiin %2.").arg(luettu.value("tila").toInt()).arg(odotettuTila);
    if( luettu.value("pvm").toDate() != odotettu.value("pvm").toDate())
        p << QObject::tr("Päivä on %1, odotettiin %2.").arg(luettu.value("pvm").toString(), odotettu.value("pvm").toDate().toString(Qt::ISODate));
    if( luettu.value("tyyppi").toInt() != odotettu.value("tyyppi").toInt())
        p << QObject::tr("Tositetyyppi on %1, odotettiin %2.").arg(luettu.value("tyyppi").toInt()).arg(odotettu.value("tyyppi").toInt());
    if( luettu.value("otsikko").toString() != odotettu.value("otsikko").toString())
        p << QObject::tr("Otsikko on \"%1\", odotettiin \"%2\".").arg(luettu.value("otsikko").toString(), odotettu.value("otsikko").toString());
    if( alkuperaisiaLiitteita >= 0 && luettu.value("liitteet").toList().size() != alkuperaisiaLiitteita)
        p << QObject::tr("Liitteitä on %1, ennen tallennusta %2.").arg(luettu.value("liitteet").toList().size()).arg(alkuperaisiaLiitteita);
    if( luettu.value("rivit").toList().size() != odotettu.value("rivit").toList().size())
        p << QObject::tr("Laskurivejä on %1, odotettiin %2.").arg(luettu.value("rivit").toList().size()).arg(odotettu.value("rivit").toList().size());

    QList<TositeVienti> odotetut;
    for(const auto& v : odotettu.value("viennit").toList())
        odotetut.append(TositeVienti(v.toMap()));
    QList<TositeVienti> luetut;
    for(const auto& v : luettu.value("viennit").toList())
        luetut.append(TositeVienti(v.toMap()));

    if( odotetut.size() != luetut.size())
        p << QObject::tr("Vientejä on %1, odotettiin %2.").arg(luetut.size()).arg(odotetut.size());

    QSet<int> odotetutIdt;
    for(const auto& o : odotetut)
        if( o.id()) odotetutIdt.insert(o.id());
    QMap<int, TositeVienti> luetutIdlla;
    QList<TositeVienti> luetutUudet;
    for(const auto& l : luetut) {
        if( odotetutIdt.contains(l.id())) luetutIdlla.insert(l.id(), l);
        else luetutUudet.append(l);
    }

    int uusiIndeksi = 0;
    for(const auto& o : odotetut) {
        TositeVienti l;
        QString kuka;
        if( o.id()) {
            kuka = QObject::tr("Vienti %1").arg(o.id());
            if( !luetutIdlla.contains(o.id())) {
                p << QObject::tr("%1 puuttuu tallennetusta tositteesta.").arg(kuka);
                continue;
            }
            l = luetutIdlla.value(o.id());
        } else {
            kuka = QObject::tr("Uusi vienti %1").arg(uusiIndeksi + 1);
            if( uusiIndeksi >= luetutUudet.size()) {
                p << QObject::tr("%1 puuttuu tallennetusta tositteesta.").arg(kuka);
                continue;
            }
            l = luetutUudet.at(uusiIndeksi++);
        }
        QStringList erot;
        if( o.pvm() != l.pvm()) erot << QStringLiteral("pvm");
        if( o.tili() != l.tili()) erot << QStringLiteral("tili");
        if( o.debetSnt() != l.debetSnt()) erot << QStringLiteral("debet");
        if( o.kreditSnt() != l.kreditSnt()) erot << QStringLiteral("kredit");
        if( o.kohdennus() != l.kohdennus()) erot << QStringLiteral("kohdennus");
        if( o.alvKoodi() != l.alvKoodi()) erot << QStringLiteral("alvkoodi");
        if( o.alvKoodi() && prosenttiSadasosina(o.alvProsentti()) != prosenttiSadasosina(l.alvProsentti())) erot << QStringLiteral("alvprosentti");
        if( o.selite() != l.selite()) erot << QStringLiteral("selite");
        const int odotettuEra = o.eraId() == Kitsas::UUSI_ERA ? l.id() : o.eraId();
        if( odotettuEra != l.eraId()) erot << QStringLiteral("era");
        if( o.kumppaniId() && o.kumppaniId() != l.kumppaniId()) erot << QStringLiteral("kumppani");
        if( !erot.isEmpty())
            p << QObject::tr("%1: kentät %2 poikkeavat odotetusta.").arg(kuka, erot.join(", "));
    }
    while( p.size() > 20) p.removeLast();
    return p;
}

QJsonObject TositeMuokkaus::varmuuskopioJson() const
{
    QJsonObject o;
    o.insert("uusi", uusi_);
    if( !uusi_) {
        o.insert("id", alkuperainen_.value("id").toInt());
        o.insert("tunnus", tunnus());
        o.insert("alkuperainen", QJsonObject::fromVariantMap(alkuperainen_));
    }
    o.insert("tallennettava", QJsonObject::fromVariantMap(tallennettava()));
    return o;
}

bool TositeMuokkaus::kirjoitaVarmuuskopio(const QString& tyokalu, const QJsonObject& sisalto,
                                          QString& polku, QString& virhe)
{
    const QString perus = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if( perus.isEmpty()) {
        virhe = QObject::tr("Varmuuskopiohakemistoa ei löydy (QStandardPaths::AppDataLocation).");
        return false;
    }
    const QString kirjanpito = kp()->asetukset()->nimi();
    const QString hakemisto = perus + QStringLiteral("/mcp-varmuuskopiot/") + siistiNimi(kirjanpito);
    if( !QDir().mkpath(hakemisto)) {
        virhe = QObject::tr("Varmuuskopiohakemiston %1 luonti epäonnistui.").arg(QDir::toNativeSeparators(hakemisto));
        return false;
    }
    const QString runko = hakemisto + QLatin1Char('/')
                          + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))
                          + QLatin1Char('-') + siistiNimi(tyokalu);
    polku = runko + QStringLiteral(".json");
    for(int i = 2; QFile::exists(polku) && i < 1000; i++)
        polku = runko + QStringLiteral("-%1.json").arg(i);

    QJsonObject kaikki = sisalto;
    kaikki.insert("kirjanpito", kirjanpito);
    kaikki.insert("tallennus", kp()->onkoPilvessa() ? QStringLiteral("pilvi") : QStringLiteral("paikallinen"));
    kaikki.insert("aika", QDateTime::currentDateTime().toString(Qt::ISODate));
    kaikki.insert("tyokalu", tyokalu);
    if( !kaikki.contains("selite"))
        kaikki.insert("selite", QObject::tr("Tositteiden alkuperäinen data (GET /tositteet/{id}) ennen MCP-muutosta sekä "
                                            "tallennettavaksi aiottu data (Tosite::tallennettava). Palautus: korjaa tosite "
                                            "Kitsaksessa alkuperäisen datan mukaiseksi."));

    QSaveFile tiedosto(polku);
    if( !tiedosto.open(QIODevice::WriteOnly)) {
        virhe = QObject::tr("Varmuuskopion %1 avaaminen epäonnistui: %2").arg(QDir::toNativeSeparators(polku), tiedosto.errorString());
        return false;
    }
    tiedosto.write(QJsonDocument(kaikki).toJson(QJsonDocument::Indented));
    if( !tiedosto.commit()) {
        virhe = QObject::tr("Varmuuskopion %1 kirjoitus epäonnistui: %2").arg(QDir::toNativeSeparators(polku), tiedosto.errorString());
        return false;
    }
    return true;
}

void TositeMuokkaus::haeViennit(const QList<int>& vientiIdt,
                                std::function<void(const QMap<int, QVariantMap>&, const QString&)> valmis)
{
    QList<int> idt;
    for(int id : vientiIdt)
        if( id > 0 && !idt.contains(id)) idt.append(id);
    if( idt.isEmpty()) {
        valmis(QMap<int, QVariantMap>(), QString());
        return;
    }

    McpKokoaja* kokoaja = new McpKokoaja(static_cast<int>(idt.size()),
        [idt, valmis](const QList<QVariant>& tulokset) {
            QMap<int, QVariantMap> tulos;
            for(int i = 0; i < idt.size(); i++) {
                const int vid = idt.at(i);
                const QVariantMap tosite = tulokset.value(i).toMap();
                QVariantMap vienti;
                for(const auto& v : tosite.value("viennit").toList()) {
                    if( v.toMap().value("id").toInt() == vid) {
                        vienti = v.toMap();
                        break;
                    }
                }
                if( vienti.isEmpty() || !tosite.value("id").toInt()) {
                    valmis(QMap<int, QVariantMap>(), QObject::tr("Vientiä id %1 ei löydy.").arg(vid));
                    return;
                }
                // HUOM: SQLite-reitti GET /tositteet?vienti= palauttaa tositetyypin väärällä avaimella,
                // joten tätä vastausta EI käytetä tositteen lataamiseen – vain sijainnin selvittämiseen.
                QVariantMap rivi;
                rivi.insert("vienti", vienti);
                rivi.insert("tosite_id", tosite.value("id").toInt());
                rivi.insert("tosite_tila", tosite.value("tila").toInt());
                rivi.insert("tosite_pvm", tosite.value("pvm").toDate());
                rivi.insert("tunnus", kp()->tositeTunnus(tosite.value("tunniste").toInt(), tosite.value("pvm").toDate(),
                                                         tosite.value("sarja").toString()));
                tulos.insert(vid, rivi);
            }
            valmis(tulos, QString());
        },
        [valmis](const QString& virhe) {
            valmis(QMap<int, QVariantMap>(), QObject::tr("Viennin haku epäonnistui: %1").arg(virhe));
        });

    for(int i = 0; i < idt.size(); i++)
        McpKutsu::hae(QStringLiteral("/tositteet"), {{QStringLiteral("vienti"), QString::number(idt.at(i))}},
                      kokoaja->okIndeksille(i), kokoaja->virheFunktio());
}

void TositeMuokkaus::tarkistaErat(const QList<EraMuutos>& muutokset, const QSet<int>& kasiteltavat,
                                  std::function<void(const QStringList&, const QString&)> valmis)
{
    auto esteet = std::make_shared<QStringList>();
    QList<int> kohteet;
    QList<EraMuutos> avaajat;

    for(const auto& m : muutokset) {
        const QString kuka = m.vientiId ? QObject::tr("Vienti %1").arg(m.vientiId) : QObject::tr("Uusi vienti");
        if( !m.poistetaan) {
            if( m.uusiEra < Kitsas::UUSI_ERA)
                *esteet << QObject::tr("%1: asiakas- ja huoneistokohtaisia eriä ei voi asettaa MCP:n kautta.").arg(kuka);
            else if( m.uusiEra > 0 && m.uusiEra != m.vientiId && m.uusiEra != m.vanhaEra && !kohteet.contains(m.uusiEra))
                kohteet.append(m.uusiEra);
            else if( m.uusiEra > 0 && m.uusiEra == m.vanhaEra && m.uusiTili != m.vanhaTili
                     && m.uusiEra != m.vientiId && !kohteet.contains(m.uusiEra))
                kohteet.append(m.uusiEra);     // tili vaihtuu, erä pysyy: erän pitää olla uudella tilillä
        }
        if( m.vientiId > 0 && m.vanhaEra == m.vientiId) {
            const bool rikkoo = m.poistetaan || m.uusiTili != m.vanhaTili || m.uusiEra != m.vientiId;
            if( rikkoo)
                avaajat.append(m);
        }
    }

    // Vaihe 2: erän avaavat viennit, joihin kuuluu muita vientejä
    auto jasenet = [esteet, avaajat, kasiteltavat, valmis]() {
        if( avaajat.isEmpty()) {
            valmis(*esteet, QString());
            return;
        }
        McpKokoaja* kokoaja = new McpKokoaja(static_cast<int>(avaajat.size()),
            [esteet, avaajat, kasiteltavat, valmis](const QList<QVariant>& tulokset) {
                for(int i = 0; i < avaajat.size(); i++) {
                    const EraMuutos& m = avaajat.at(i);
                    QStringList muut;
                    for(const auto& v : tulokset.value(i).toList()) {
                        const TositeVienti tv(v.toMap());
                        if( tv.eraId() == m.vientiId && tv.id() != m.vientiId && !kasiteltavat.contains(tv.id()))
                            muut << QString::number(tv.id());
                    }
                    if( !muut.isEmpty()) {
                        const int n = static_cast<int>(muut.size());
                        while( muut.size() > 8) muut.removeLast();
                        *esteet << QObject::tr("Vienti %1 avaa tase-erän, johon kuuluu %2 muuta vientiä (id %3%4). Erän avaavaa vientiä "
                                               "ei voi poistaa eikä siirtää toiselle tilille tai toiseen erään, koska ne jäisivät ilman erää. "
                                               "Kohdista ensin nämä viennit (erat_kohdista) tai tee korjaus Kitsaksessa.")
                                        .arg(m.vientiId).arg(n).arg(muut.join(", "), n > 8 ? QStringLiteral(", …") : QString());
                    }
                }
                valmis(*esteet, QString());
            },
            [valmis](const QString& virhe) {
                valmis(QStringList(), QObject::tr("Erän vientien haku epäonnistui: %1").arg(virhe));
            });
        for(int i = 0; i < avaajat.size(); i++)
            McpKutsu::hae(QStringLiteral("/viennit"),
                          {{QStringLiteral("tili"), QString::number(avaajat.at(i).vanhaTili)},
                           {QStringLiteral("era"), QString::number(avaajat.at(i).vientiId)}},
                          kokoaja->okIndeksille(i), kokoaja->virheFunktio());
    };

    // Vaihe 1: kohde-erien olemassaolo ja tili
    haeViennit(kohteet, [esteet, muutokset, jasenet, valmis](const QMap<int, QVariantMap>& tulos, const QString& virhe) {
        if( !virhe.isEmpty()) {
            valmis(QStringList(), QObject::tr("Kohde-erän tarkistus epäonnistui: %1").arg(virhe));
            return;
        }
        for(const auto& m : muutokset) {
            if( m.poistetaan || m.uusiEra <= 0 || m.uusiEra == m.vientiId || !tulos.contains(m.uusiEra))
                continue;
            if( m.vientiId && m.uusiEra == m.vanhaEra && m.uusiTili == m.vanhaTili)
                continue;   // erä ja tili ennallaan
            const QString kuka = m.vientiId ? QObject::tr("Vienti %1").arg(m.vientiId) : QObject::tr("Uusi vienti");
            const QVariantMap rivi = tulos.value(m.uusiEra);
            const TositeVienti kohde(rivi.value("vienti").toMap());
            if( rivi.value("tosite_tila").toInt() < Tosite::KIRJANPIDOSSA)
                *esteet << QObject::tr("%1: kohde-erän %2 tosite ei ole kirjanpidossa.").arg(kuka).arg(m.uusiEra);
            else if( kohde.eraId() != m.uusiEra)
                *esteet << QObject::tr("%1: vienti %2 ei avaa tase-erää (sen erä on %3). Anna erän avaavan viennin id.")
                               .arg(kuka).arg(m.uusiEra).arg(kohde.eraId());
            else if( kohde.tili() != m.uusiTili)
                *esteet << QObject::tr("%1: kohde-erä %2 on tilillä %3, mutta vienti on tilillä %4. Erän pitää olla samalla tilillä.")
                               .arg(kuka).arg(m.uusiEra).arg(kohde.tili()).arg(m.uusiTili);
        }
        jasenet();
    });
}

// ---------------------------------------------------------------------------
// Laajennukset: uuden tositteen tila, liitteet, sallitut kenttämuutokset
// ---------------------------------------------------------------------------

void TositeMuokkaus::asetaUudenTila(int tila)
{
    if( uusi_)
        alkuperainenTila_ = tila;
}

void TositeMuokkaus::salliKentanMuutos(const QString& kentta)
{
    sallitutKentat_.insert(kentta);
}

bool TositeMuokkaus::lueLiitetiedosto(const QString& polku, QByteArray& sisalto, LiiteTieto& tieto, QString& virhe)
{
    const QString natiivi = QDir::toNativeSeparators(polku);
    QFileInfo info(polku);
    if( polku.trimmed().isEmpty() || !info.isAbsolute()) {
        virhe = QObject::tr("Liitteen polku \"%1\" ei ole absoluuttinen tiedostopolku.").arg(natiivi);
        return false;
    }
    if( !info.exists() || !info.isFile()) {
        virhe = QObject::tr("Liitetiedostoa %1 ei löydy (tai se ei ole tavallinen tiedosto).").arg(natiivi);
        return false;
    }
    if( !info.isReadable()) {
        virhe = QObject::tr("Liitetiedostoa %1 ei voi lukea.").arg(natiivi);
        return false;
    }
    if( info.size() <= 0) {
        virhe = QObject::tr("Liitetiedosto %1 on tyhjä.").arg(natiivi);
        return false;
    }
    if( info.size() > LIITE_MAKSIMI) {
        virhe = QObject::tr("Liitetiedosto %1 on liian suuri (%2 Mt). Kitsas hyväksyy enintään 10 Mt:n liitteen.")
                    .arg(natiivi).arg(info.size() / (1024.0 * 1024.0), 0, 'f', 1);
        return false;
    }

    QFile tiedosto(info.absoluteFilePath());
    if( !tiedosto.open(QIODevice::ReadOnly)) {
        virhe = QObject::tr("Liitetiedoston %1 avaaminen epäonnistui: %2").arg(natiivi, tiedosto.errorString());
        return false;
    }
    sisalto = tiedosto.readAll();
    tiedosto.close();
    if( sisalto.size() != info.size() || sisalto.isEmpty()) {
        virhe = QObject::tr("Liitetiedoston %1 lukeminen epäonnistui (luettiin %2 / %3 tavua).")
                    .arg(natiivi).arg(sisalto.size()).arg(info.size());
        return false;
    }
    if( sisalto.size() > LIITE_MAKSIMI) {
        virhe = QObject::tr("Liitetiedosto %1 on liian suuri.").arg(natiivi);
        return false;
    }

    const QString tyyppi = KpKysely::tiedostotyyppi(sisalto);
    if( tyyppi == QLatin1String("application/octet-stream")) {
        // Käyttöliittymä kysyisi tässä vahvistuksen ikkunalla – MCP ei lisää tunnistamattomia tiedostoja
        virhe = QObject::tr("Liitetiedoston %1 tyyppiä ei tunnistettu. Kitsas ei välttämättä voi näyttää tiedostoa eikä "
                            "sisällyttää sitä arkistoon; lisää se tarvittaessa Kitsaksessa. Tuetut: PDF, JPEG, PNG, XML, CSV, teksti.")
                    .arg(natiivi);
        return false;
    }
    const QByteArray alku = sisalto.left(128);
    if( sisalto.size() > 100 * 1024 && (alku.contains(QByteArray("<html")) || alku.contains(QByteArray("<HTML")))) {
        // LiitteetModel::esikasittely muuntaisi HTML:n PDF:ksi; koko voisi kasvaa yli rajan (ikkuna)
        virhe = QObject::tr("Liitetiedosto %1 on suuri HTML-tiedosto. Tallenna se ensin PDF:ksi.").arg(natiivi);
        return false;
    }

    tieto.nimi = info.fileName();
    tieto.polku = info.absoluteFilePath();
    tieto.tyyppi = tyyppi;
    tieto.koko = sisalto.size();
    tieto.tiiviste = QString::fromLatin1(QCryptographicHash::hash(sisalto, QCryptographicHash::Sha256).toHex().left(16));
    return true;
}

bool TositeMuokkaus::lisaaLiite(const QByteArray& sisalto, const LiiteTieto& tieto, QString& virhe)
{
    if( sisalto.isEmpty() || sisalto.size() > LIITE_MAKSIMI) {
        virhe = QObject::tr("Liitteen %1 koko ei kelpaa.").arg(tieto.nimi);
        return false;
    }
    if( tieto.nimi.trimmed().isEmpty()) {
        virhe = QObject::tr("Liitteen nimi puuttuu.");
        return false;
    }
    if( KpKysely::tiedostotyyppi(sisalto) == QLatin1String("application/octet-stream")) {
        virhe = QObject::tr("Liitteen %1 tyyppiä ei tunnistettu.").arg(tieto.nimi);
        return false;
    }
    // Sama mekanismi kuin käyttöliittymässä: Liite tilassa TALLENNETTAVA, jonka Tosite::tallenna
    // lähettää tositteen tallennuksen jälkeen (LiitteetModel::tallennaLiitteet -> Liite::tallenna).
    // lisaa() (toisin kuin lisaaHeti) ei käynnistä tuontia eikä kysy mitään; esikasittely() voi
    // pienentää kuvan JPEG:ksi kuten käyttöliittymässäkin. Kokoraja on tarkistettu etukäteen.
    const int ennen = tosite_->liitteet()->tallennettaviaLiitteita();
    if( !tosite_->liitteet()->lisaa(sisalto, tieto.nimi)) {
        virhe = QObject::tr("Kitsas ei hyväksynyt liitettä %1.").arg(tieto.nimi);
        return false;
    }
    if( tosite_->liitteet()->tallennettaviaLiitteita() != ennen + 1) {
        virhe = QObject::tr("Liitteen %1 lisääminen tositteelle epäonnistui.").arg(tieto.nimi);
        return false;
    }
    liitteet_.append(tieto);
    return true;
}
