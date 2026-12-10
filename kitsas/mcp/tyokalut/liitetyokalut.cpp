/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Liitteiden lukutyökalu:
 *   liite   GET /tositteet/{id} (liitteen metatiedot) + GET /liitteet/{liiteId} (tiedoston tavut)
 *
 * Reittien vastausmuodot (ks. sqlite/routes/liitteetroute.cpp ja tositeroute.cpp):
 *   /liitteet/{id}   -> QByteArray (tiedoston sisältö). Pilvi palauttaa samoin tavut; jos
 *                       palvelin merkitsee sisällön JSONiksi, PilviKysely jäsentää sen, joten
 *                       varaudutaan myös QVariantMap/QVariantList-vastaukseen.
 *   /tositteet/{id}  -> { ..., liitteet: [ {id, nimi, tyyppi (mime), roolinimi, json...} ] }
 *
 * PDF luetaan QPdfDocumentilla QBufferista: ei-sekventiaalisesta laitteesta lataus on
 * synkroninen (status Ready heti load()-kutsun jälkeen). Mitään ikkunoita ei avata.
 * Tiliotteen ja laskun tulkinta käyttää Kitsaksen omia tuojia (tuonti/pdftiliote/PdfTilioteTuonti,
 * tuonti/pdf/PdfLaskunTuoja, tuonti/titotuonti), samoin kuin liitteen lisäyksessä
 * (liite/liitteetmodel.cpp). CSV-tuontia ei käytetä, koska se on dialogi.
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpkutsu.h"
#include "mcp/mcpapu.h"

#include "db/kirjanpito.h"
#include "db/yhteysmodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "model/euro.h"

#include "tuonti/pdf/pdftiedosto.h"
#include "tuonti/pdf/pdflaskuntuoja.h"
#include "tuonti/pdftiliote/pdftiliotetuonti.h"
#include "tuonti/titotuonti.h"

#include <QPdfDocument>
#include <QPdfSelection>
#include <QBuffer>
#include <QImage>
#include <QPainter>
#include <QMimeDatabase>
#include <QMimeType>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonDocument>
#include <QVariantMap>
#include <QVariantList>
#include <QStringList>
#include <QDate>
#include <QSizeF>
#include <QSize>

#include <algorithm>
#include <cmath>
#include <climits>
#include <exception>

namespace {

// ---------------------------------------------------------------------------
// Rajat
// ---------------------------------------------------------------------------

/** Tekstiksi luettavien sivujen oletusmäärä, kun sivuja ei rajata */
constexpr int TEKSTISIVUT_OLETUS = 10;
/** Tekstin enimmäispituus merkkeinä (kaikki sivut yhteensä) */
constexpr int TEKSTI_ENINTAAN = 100000;
/** Tekstitiedoston enimmäispituus merkkeinä */
constexpr int TEKSTITIEDOSTO_ENINTAAN = 60000;
/** Renderöitävien PDF-sivujen enimmäismäärä */
constexpr int KUVASIVUT_ENINTAAN = 5;
/** Kuvien yhteiskoko base64-koodattuna (noin 3 Mt) */
constexpr qlonglong KUVAT_ENINTAAN_TAVUA = 3LL * 1024 * 1024;
/** PDF-sivujen renderöintitarkkuus */
constexpr int DPI_OLETUS = 130;
constexpr int DPI_MIN = 60;
constexpr int DPI_MAX = 200;
/** Kuvan pisimmän sivun enimmäispituus pikseleinä */
constexpr int KUVA_MAKSIMI_PX = 2000;
/** Kuva-liitteen pisimmän sivun enimmäispituus */
constexpr int KUVALIITE_MAKSIMI_PX = 1600;
/** Tulkinnan tapahtumarivien enimmäismäärä */
constexpr int TAPAHTUMAT_ENINTAAN = 1000;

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

/** Päivämäärä ISO-muodossa (QDate tai merkkijono) */
QString pvmTeksti(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return QString();
    const QDate pvm = arvo.toDate();
    if( pvm.isValid())
        return pvm.toString(Qt::ISODate);
    return arvo.toString().left(10);
}

/** Rahasumma euroina (merkkijono "12.34", luku tai Euro) */
double euroa(const QVariant& arvo)
{
    if( !arvo.isValid() || arvo.isNull())
        return 0.0;
    if( arvo.typeId() == qMetaTypeId<Euro>())
        return McpApu::sentitEuroiksi(arvo.value<Euro>().cents());
    return McpApu::sentitEuroiksi(McpApu::sentteina(arvo));
}

/**
 * Tulkitsee sivuvalinnan, esim. "1-3", "2", "1,3,5-6", "4-" (sivulta 4 loppuun).
 * Palauttaa 0-pohjaiset sivunumerot nousevassa järjestyksessä.
 */
bool tulkitseSivut(const QString& teksti, int sivumaara, QList<int>& sivut, QString& virhe)
{
    sivut.clear();
    const QStringList osat = teksti.split(QChar(','), Qt::SkipEmptyParts);
    for(QString osa : osat) {
        osa = osa.trimmed();
        if( osa.isEmpty())
            continue;
        int alku = 0;
        int loppu = 0;
        bool ok1 = true;
        bool ok2 = true;
        const int viiva = osa.indexOf(QChar('-'));
        if( viiva < 0) {
            alku = osa.toInt(&ok1);
            loppu = alku;
        } else {
            const QString a = osa.left(viiva).trimmed();
            const QString b = osa.mid(viiva + 1).trimmed();
            alku = a.isEmpty() ? 1 : a.toInt(&ok1);
            loppu = b.isEmpty() ? sivumaara : b.toInt(&ok2);
        }
        if( !ok1 || !ok2 || alku < 1 || loppu < alku) {
            virhe = QStringLiteral("Virheellinen sivuvalinta '%1'. Käytä muotoa \"1-3\", \"2\" tai \"1,3,5-6\".").arg(teksti);
            return false;
        }
        if( alku > sivumaara) {
            virhe = QStringLiteral("Sivua %1 ei ole: liitteessä on %2 sivua.").arg(alku).arg(sivumaara);
            return false;
        }
        loppu = std::min(loppu, sivumaara);
        for(int s = alku; s <= loppu; s++) {
            if( !sivut.contains(s - 1))
                sivut.append(s - 1);
        }
    }
    std::sort(sivut.begin(), sivut.end());
    if( sivut.isEmpty()) {
        virhe = QStringLiteral("Sivuvalinta '%1' ei sisällä yhtään sivua.").arg(teksti);
        return false;
    }
    return true;
}

/** Tekstin dekoodaus: UTF-8, ellei se ole selvästi virheellistä, muuten Latin-1 */
QString dekoodaaTeksti(const QByteArray& data)
{
    QByteArray tavut = data;
    if( tavut.startsWith("\xEF\xBB\xBF"))
        tavut = tavut.mid(3);
    const QString utf8 = QString::fromUtf8(tavut);
    if( !utf8.contains(QChar(QChar::ReplacementCharacter)))
        return utf8;
    return QString::fromLatin1(tavut);
}

/** Kuva valkoiselle taustalle (JPEG ei tue läpinäkyvyyttä) */
QImage valkoiselle(const QImage& kuva)
{
    QImage tausta(kuva.size(), QImage::Format_RGB32);
    tausta.fill(Qt::white);
    QPainter maalari(&tausta);
    maalari.drawImage(0, 0, kuva);
    maalari.end();
    return tausta;
}

/** Koodaa kuvan tavuiksi annetussa muodossa ("JPEG" tai "PNG") */
QByteArray koodaaKuva(const QImage& kuva, const char* muoto, int laatu)
{
    QByteArray tavut;
    QBuffer puskuri(&tavut);
    if( !puskuri.open(QIODevice::WriteOnly))
        return QByteArray();
    if( !kuva.save(&puskuri, muoto, laatu))
        return QByteArray();
    puskuri.close();
    return tavut;
}

/** Skaalaa kuvan niin, että pisin sivu on enintään maksimi pikseliä */
QImage rajaaKoko(const QImage& kuva, int maksimi)
{
    if( kuva.width() <= maksimi && kuva.height() <= maksimi)
        return kuva;
    return kuva.scaled(maksimi, maksimi, Qt::KeepAspectRatio, Qt::SmoothTransformation);
}

/**
 * Koodattu kuva MCP-sisältölohkoksi. jpeg=true → JPEG (laatu), muuten PNG.
 * Palauttaa tyhjän tavujonon, jos koodaus ei onnistu.
 */
struct KoodattuKuva {
    QByteArray tavut;
    QString mime;
};

KoodattuKuva koodaa(const QImage& kuva, bool jpeg, int laatu)
{
    KoodattuKuva tulos;
    if( jpeg) {
        tulos.tavut = koodaaKuva(valkoiselle(kuva), "JPEG", laatu);
        tulos.mime = QStringLiteral("image/jpeg");
    }
    if( tulos.tavut.isEmpty()) {
        // PNG on aina käytettävissä (JPEG-liitännäinen voi puuttua)
        tulos.tavut = koodaaKuva(kuva, "PNG", -1);
        tulos.mime = QStringLiteral("image/png");
    }
    return tulos;
}

QJsonObject kuvaLohko(const KoodattuKuva& kuva)
{
    return QJsonObject{
        {"type", "image"},
        {"data", QString::fromLatin1(kuva.tavut.toBase64())},
        {"mimeType", kuva.mime}
    };
}

qlonglong base64Koko(qlonglong tavuja)
{
    return ((tavuja + 2) / 3) * 4;
}

QString pdfVirhe(QPdfDocument::Error virhe)
{
    switch (virhe) {
    case QPdfDocument::Error::IncorrectPassword:
        return QStringLiteral("PDF on salasanasuojattu, eikä sitä voi lukea.");
    case QPdfDocument::Error::UnsupportedSecurityScheme:
        return QStringLiteral("PDF:n suojausmenetelmää ei tueta.");
    case QPdfDocument::Error::InvalidFileFormat:
        return QStringLiteral("Tiedosto ei ole kelvollinen PDF.");
    case QPdfDocument::Error::DataNotYetAvailable:
        return QStringLiteral("PDF:n lataus ei valmistunut.");
    default:
        return QStringLiteral("PDF:n avaaminen epäonnistui.");
    }
}

// ---------------------------------------------------------------------------
// Tulkinnat
// ---------------------------------------------------------------------------

/** Tiliotteen tuontikartta ({iban, kausitunnus, alkupvm, loppupvm, tapahtumat}) JSONiksi */
QJsonObject tilioteTulkintaJson(const QVariantMap& map)
{
    QJsonObject tulos;
    if( map.isEmpty()) {
        tulos.insert("onnistui", false);
        tulos.insert("huomio", QStringLiteral("Tiliotetta ei tunnistettu. Kitsaksen tuoja tukee suomalaisten pankkien "
                                              "PDF-tiliotteita ja konekielistä TITO-tiliotetta. Lue tiedot tekstistä tai kuvista."));
        return tulos;
    }
    const QString iban = map.value("iban").toString();
    if( !iban.isEmpty()) {
        tulos.insert("iban", iban);
        const Tili tili = kp()->tilit()->tiliIbanilla(iban);
        if( tili.numero()) {
            tulos.insert("tili", tili.numero());
            tulos.insert("tili_nimi", tili.nimi());
        } else {
            tulos.insert("tili_huomio", QStringLiteral("Tilikartasta ei löytynyt pankkitiliä tällä IBANilla."));
        }
    }
    if( !map.value("kausitunnus").toString().isEmpty())
        tulos.insert("kausitunnus", map.value("kausitunnus").toString());
    if( !pvmTeksti(map.value("alkupvm")).isEmpty())
        tulos.insert("alkupvm", pvmTeksti(map.value("alkupvm")));
    if( !pvmTeksti(map.value("loppupvm")).isEmpty())
        tulos.insert("loppupvm", pvmTeksti(map.value("loppupvm")));

    const QVariantList tapahtumat = map.value("tapahtumat").toList();
    QJsonArray rivit;
    qlonglong panot = 0;
    qlonglong otot = 0;
    int numero = 0;
    for(const QVariant& item : tapahtumat) {
        const QVariantMap t = item.toMap();
        if( t.isEmpty())
            continue;
        numero++;
        const qlonglong sentit = McpApu::sentteina(t.value("euro"));
        if( sentit > 0)
            panot += sentit;
        else
            otot -= sentit;
        if( numero > TAPAHTUMAT_ENINTAAN)
            continue;
        QJsonObject rivi;
        rivi.insert("rivi", numero);
        rivi.insert("pvm", pvmTeksti(t.value("pvm")));
        rivi.insert("summa", McpApu::sentitEuroiksi(sentit));
        if( !t.value("saajamaksaja").toString().isEmpty())
            rivi.insert("saaja_maksaja", t.value("saajamaksaja").toString());
        if( !t.value("viite").toString().isEmpty())
            rivi.insert("viite", t.value("viite").toString());
        if( !t.value("arkistotunnus").toString().isEmpty())
            rivi.insert("arkistotunnus", t.value("arkistotunnus").toString());
        if( !t.value("selite").toString().isEmpty())
            rivi.insert("selite", t.value("selite").toString());
        if( !t.value("iban").toString().isEmpty())
            rivi.insert("iban", t.value("iban").toString());
        if( t.value("ktokoodi").toInt())
            rivi.insert("ktokoodi", t.value("ktokoodi").toInt());
        if( !pvmTeksti(t.value("ostopvm")).isEmpty())
            rivi.insert("ostopvm", pvmTeksti(t.value("ostopvm")));
        rivit.append(rivi);
    }
    tulos.insert("onnistui", numero > 0);
    tulos.insert("tapahtumia", numero);
    tulos.insert("panot", McpApu::sentitEuroiksi(panot));
    tulos.insert("otot", McpApu::sentitEuroiksi(otot));
    tulos.insert("muutos", McpApu::sentitEuroiksi(panot - otot));
    tulos.insert("tapahtumat", rivit);
    if( numero > TAPAHTUMAT_ENINTAAN)
        tulos.insert("tapahtumat_rajattu", QStringLiteral("Näytetään %1 ensimmäistä tapahtumaa %2:sta.")
                                               .arg(TAPAHTUMAT_ENINTAAN).arg(numero));
    if( numero == 0)
        tulos.insert("huomio", QStringLiteral("Tiliotteelta ei tunnistettu tapahtumia. Lue tiedot tekstistä tai kuvista."));
    tulos.insert("summat_huomio", QStringLiteral("summa: + = tilille (pano), − = tililtä (otto)."));
    return tulos;
}

/** PdfLaskunTuojan tulos JSONiksi */
QJsonObject laskuTulkintaJson(const QVariantMap& map)
{
    QJsonObject tulos;
    if( map.isEmpty()) {
        tulos.insert("onnistui", false);
        tulos.insert("huomio", QStringLiteral("Laskun tietoja ei tunnistettu. Lue tiedot tekstistä tai kuvista."));
        return tulos;
    }
    const int tyyppi = map.value("tyyppi").toInt();
    tulos.insert("tyyppi", tyyppi == 200 ? QStringLiteral("myynti") : QStringLiteral("osto"));
    if( !pvmTeksti(map.value("tositepvm")).isEmpty())
        tulos.insert("laskupvm", pvmTeksti(map.value("tositepvm")));
    if( !pvmTeksti(map.value("erapvm")).isEmpty())
        tulos.insert("erapvm", pvmTeksti(map.value("erapvm")));
    if( !map.value("viite").toString().isEmpty())
        tulos.insert("viite", map.value("viite").toString());
    if( !map.value("laskunnumero").toString().isEmpty())
        tulos.insert("laskunumero", map.value("laskunnumero").toString());
    if( map.contains("summa"))
        tulos.insert("summa", McpApu::euro(euroa(map.value("summa"))));

    QJsonArray ibanit;
    const QVariant ibanArvo = map.value("iban");
    const QStringList ibanLista = ibanArvo.toStringList();
    for(const QString& iban : ibanLista)
        if( !iban.isEmpty())
            ibanit.append(iban);
    if( ibanLista.isEmpty() && !ibanArvo.toString().isEmpty())
        ibanit.append(ibanArvo.toString());
    if( !ibanit.isEmpty())
        tulos.insert("iban", ibanit);

    QJsonObject kumppani;
    if( !map.value("kumppaninimi").toString().isEmpty())
        kumppani.insert("nimi", map.value("kumppaninimi").toString());
    if( !map.value("kumppaniosoite").toString().isEmpty())
        kumppani.insert("osoite", map.value("kumppaniosoite").toString());
    if( !map.value("kumppanipostinumero").toString().isEmpty())
        kumppani.insert("postinumero", map.value("kumppanipostinumero").toString());
    if( !map.value("kumppanikaupunki").toString().isEmpty())
        kumppani.insert("kaupunki", map.value("kumppanikaupunki").toString());
    if( !map.value("kumppaniytunnus").toString().isEmpty())
        kumppani.insert("ytunnus", map.value("kumppaniytunnus").toString());
    if( !kumppani.isEmpty())
        tulos.insert("kumppani", kumppani);

    tulos.insert("onnistui", tulos.contains("summa") || tulos.contains("viite") || tulos.contains("erapvm"));
    tulos.insert("huomio", QStringLiteral("Automaattinen tulkinta voi olla puutteellinen; tarkista tiedot tekstistä."));
    return tulos;
}

// ---------------------------------------------------------------------------
// Liitteen käsittely
// ---------------------------------------------------------------------------

struct LiiteAsetukset
{
    QString sivuvalinta;     // tyhjä = oletus
    bool kuvat = false;
    bool kuvatAnnettu = false;
    bool jpeg = true;
    int dpi = DPI_OLETUS;
    QString tulkitse;        // "", "tiliote", "lasku"
    bool teksti = true;
};

struct LiitteenTiedot
{
    int id = 0;
    int tositeId = 0;
    QString nimi;
    QString mime;
    QString rooli;
};

/** PDF-liitteen käsittely: teksti sivuittain, renderöidyt sivut ja tulkinta */
McpTulos kasittelePdf(const QByteArray& data, QJsonObject tulos, const LiiteAsetukset& a)
{
    QByteArray kopio(data);
    QBuffer puskuri(&kopio);
    if( !puskuri.open(QIODevice::ReadOnly))
        return McpTulos::epaonnistui(QStringLiteral("PDF-liitteen lukeminen muistista epäonnistui."));

    McpTulos valmis;
    {
        QPdfDocument doc(nullptr);
        doc.load(&puskuri);
        if( doc.status() != QPdfDocument::Status::Ready) {
            const QString virhe = pdfVirhe(doc.error());
            doc.close();
            return McpTulos::epaonnistui(virhe + QStringLiteral(" (liite %1)").arg(tulos.value("liite_id").toInt()));
        }

        const int sivumaara = doc.pageCount();
        tulos.insert("tyyppi", QStringLiteral("pdf"));
        tulos.insert("sivumaara", sivumaara);
        if( sivumaara <= 0) {
            doc.close();
            tulos.insert("huomiot", QJsonArray{QStringLiteral("PDF:ssä ei ole sivuja.")});
            return McpTulos::ok(tulos);
        }

        // Sivuvalinta
        QList<int> sivut;
        bool sivutRajattuOletuksella = false;
        if( !a.sivuvalinta.trimmed().isEmpty()) {
            QString virhe;
            if( !tulkitseSivut(a.sivuvalinta, sivumaara, sivut, virhe)) {
                doc.close();
                return McpTulos::epaonnistui(virhe);
            }
        } else {
            for(int i = 0; i < sivumaara && i < TEKSTISIVUT_OLETUS; i++)
                sivut.append(i);
            sivutRajattuOletuksella = sivumaara > TEKSTISIVUT_OLETUS;
        }

        QJsonArray huomiot;

        // Teksti sivuittain
        if( a.teksti) {
            QJsonArray sivuTekstit;
            int merkkeja = 0;
            int tekstittomia = 0;
            bool rajattu = false;
            for(int s : sivut) {
                QString teksti = doc.getAllText(s).text();
                if( teksti.trimmed().isEmpty())
                    tekstittomia++;
                QJsonObject sivu{{"sivu", s + 1}};
                if( merkkeja + teksti.length() > TEKSTI_ENINTAAN) {
                    const int jaljella = std::max(0, TEKSTI_ENINTAAN - merkkeja);
                    teksti = teksti.left(jaljella);
                    sivu.insert("rajattu", true);
                    rajattu = true;
                }
                merkkeja += teksti.length();
                sivu.insert("teksti", teksti);
                sivuTekstit.append(sivu);
                if( rajattu)
                    break;
            }
            tulos.insert("sivut", sivuTekstit);
            if( rajattu)
                huomiot.append(QStringLiteral("Teksti katkaistiin %1 merkkiin. Rajaa sivuja parametrilla sivut.").arg(TEKSTI_ENINTAAN));
            if( sivutRajattuOletuksella)
                huomiot.append(QStringLiteral("Tekstinä palautettiin sivut 1–%1 (%2 sivusta). Muut sivut saat parametrilla sivut, esim. \"%3-%4\".")
                                   .arg(TEKSTISIVUT_OLETUS).arg(sivumaara).arg(TEKSTISIVUT_OLETUS + 1).arg(sivumaara));
            if( tekstittomia > 0 && tekstittomia == sivut.size())
                huomiot.append(QStringLiteral("PDF:ssä ei ole tekstikerrosta (todennäköisesti skannattu kuva). Pyydä sivut kuvina parametrilla kuvat=true."));
            else if( tekstittomia > 0)
                huomiot.append(QStringLiteral("%1 sivulla ei ole tekstiä; ne voi lukea kuvina (kuvat=true).").arg(tekstittomia));
        }

        // Tulkinta
        if( a.tulkitse == "tiliote" || a.tulkitse == "lasku") {
            try {
                Tuonti::PdfTiedosto tiedosto(&doc);
                tiedosto.lueEnsimmainenSivu(doc.getAllText(0));
                if( a.tulkitse == "tiliote") {
                    tiedosto.lueLoputSivut();
                    Tuonti::PdfTilioteTuonti tuoja;
                    tulos.insert("tulkinta", tilioteTulkintaJson(tuoja.tuo(&tiedosto)));
                } else {
                    Tuonti::PdfLaskunTuoja tuoja(&tiedosto, kp()->tuontiInfo());
                    tulos.insert("tulkinta", laskuTulkintaJson(tuoja.tuo()));
                }
            } catch (const std::exception& e) {
                tulos.insert("tulkinta", QJsonObject{{"onnistui", false},
                                                     {"huomio", QStringLiteral("Tulkinta epäonnistui: %1").arg(QString::fromLocal8Bit(e.what()))}});
            } catch (...) {
                tulos.insert("tulkinta", QJsonObject{{"onnistui", false},
                                                     {"huomio", QStringLiteral("Tulkinta epäonnistui.")}});
            }
        }

        // Sivut kuvina
        if( a.kuvat) {
            QJsonArray kuvaTiedot;
            qlonglong yhteensa = 0;
            int renderoity = 0;
            bool kokoRaja = false;
            const double kerroin = a.dpi / 72.0;
            for(int s : sivut) {
                if( renderoity >= KUVASIVUT_ENINTAAN)
                    break;
                const QSizeF pisteet = doc.pagePointSize(s);
                QSize koko(qRound(pisteet.width() * kerroin), qRound(pisteet.height() * kerroin));
                if( koko.width() <= 0 || koko.height() <= 0)
                    continue;
                if( koko.width() > KUVA_MAKSIMI_PX || koko.height() > KUVA_MAKSIMI_PX)
                    koko.scale(KUVA_MAKSIMI_PX, KUVA_MAKSIMI_PX, Qt::KeepAspectRatio);

                QImage kuva;
                try {
                    kuva = doc.render(s, koko);
                } catch (...) {
                    kuva = QImage();
                }
                if( kuva.isNull()) {
                    huomiot.append(QStringLiteral("Sivun %1 renderöinti epäonnistui.").arg(s + 1));
                    continue;
                }

                KoodattuKuva koodattu = koodaa(kuva, a.jpeg, 80);
                if( yhteensa + base64Koko(koodattu.tavut.size()) > KUVAT_ENINTAAN_TAVUA) {
                    // Yritetään pienempänä ja heikommalla laadulla
                    const QImage pienempi = kuva.scaled(kuva.width() * 3 / 4, kuva.height() * 3 / 4,
                                                        Qt::KeepAspectRatio, Qt::SmoothTransformation);
                    koodattu = koodaa(pienempi, true, 55);
                    kuva = pienempi;
                }
                if( koodattu.tavut.isEmpty() || yhteensa + base64Koko(koodattu.tavut.size()) > KUVAT_ENINTAAN_TAVUA) {
                    kokoRaja = true;
                    break;
                }
                yhteensa += base64Koko(koodattu.tavut.size());
                valmis.lisasisalto.append(kuvaLohko(koodattu));
                kuvaTiedot.append(QJsonObject{
                    {"sivu", s + 1},
                    {"leveys", kuva.width()},
                    {"korkeus", kuva.height()},
                    {"mime", koodattu.mime},
                    {"tavua", koodattu.tavut.size()}
                });
                renderoity++;
            }
            tulos.insert("kuvat", kuvaTiedot);
            if( kokoRaja)
                huomiot.append(QStringLiteral("Kuvien yhteiskoko on rajattu noin 3 megatavuun; kaikkia pyydettyjä sivuja ei palautettu. "
                                              "Pyydä loput sivut erikseen parametrilla sivut."));
            if( renderoity >= KUVASIVUT_ENINTAAN && sivut.size() > KUVASIVUT_ENINTAAN)
                huomiot.append(QStringLiteral("Kuvina palautetaan enintään %1 sivua kerrallaan; pyydä muut sivut parametrilla sivut.")
                                   .arg(KUVASIVUT_ENINTAAN));
            if( renderoity > 0)
                huomiot.append(QStringLiteral("Sivujen kuvat ovat vastauksen kuvalohkoina samassa järjestyksessä kuin kentässä kuvat."));
        }

        if( !huomiot.isEmpty())
            tulos.insert("huomiot", huomiot);
        doc.close();
    }
    puskuri.close();

    valmis.data = tulos;
    return valmis;
}

/** Kuvaliitteen käsittely: palautetaan kuva (skaalattuna) sisältölohkona */
McpTulos kasitteleKuva(const QByteArray& data, const QString& mime, QJsonObject tulos, const LiiteAsetukset& a)
{
    McpTulos valmis;
    QJsonArray huomiot;
    tulos.insert("tyyppi", QStringLiteral("kuva"));

    const QImage kuva = QImage::fromData(data);
    if( kuva.isNull()) {
        huomiot.append(QStringLiteral("Kuvatiedostoa ei voitu avata (muotoa ei tueta)."));
        tulos.insert("huomiot", huomiot);
        valmis.data = tulos;
        return valmis;
    }
    tulos.insert("leveys", kuva.width());
    tulos.insert("korkeus", kuva.height());

    if( !a.kuvat) {
        huomiot.append(QStringLiteral("Kuvaa ei palautettu, koska kuvat=false."));
    } else {
        // Alkuperäinen sellaisenaan, jos muoto kelpaa ja koko on kohtuullinen
        const bool kelpaavaMuoto = mime == "image/jpeg" || mime == "image/png" || mime == "image/gif" || mime == "image/webp";
        KoodattuKuva koodattu;
        if( kelpaavaMuoto && kuva.width() <= KUVALIITE_MAKSIMI_PX && kuva.height() <= KUVALIITE_MAKSIMI_PX
            && base64Koko(data.size()) <= KUVAT_ENINTAAN_TAVUA) {
            koodattu.tavut = data;
            koodattu.mime = mime;
        } else {
            QImage skaalattu = rajaaKoko(kuva, KUVALIITE_MAKSIMI_PX);
            koodattu = koodaa(skaalattu, a.jpeg || mime == "image/jpeg", 80);
            if( base64Koko(koodattu.tavut.size()) > KUVAT_ENINTAAN_TAVUA) {
                skaalattu = rajaaKoko(kuva, KUVALIITE_MAKSIMI_PX * 2 / 3);
                koodattu = koodaa(skaalattu, true, 60);
            }
            if( koodattu.tavut.size() > 0 && skaalattu.size() != kuva.size())
                huomiot.append(QStringLiteral("Kuva skaalattiin kokoon %1×%2.").arg(skaalattu.width()).arg(skaalattu.height()));
        }
        if( koodattu.tavut.isEmpty() || base64Koko(koodattu.tavut.size()) > KUVAT_ENINTAAN_TAVUA) {
            huomiot.append(QStringLiteral("Kuvaa ei voitu palauttaa kokorajoituksen (noin 3 Mt) vuoksi."));
        } else {
            valmis.lisasisalto.append(kuvaLohko(koodattu));
            tulos.insert("kuvat", QJsonArray{ QJsonObject{
                {"mime", koodattu.mime},
                {"tavua", koodattu.tavut.size()}
            }});
            huomiot.append(QStringLiteral("Kuva on vastauksen kuvalohkona."));
        }
    }
    if( !a.tulkitse.isEmpty())
        huomiot.append(QStringLiteral("Kuvaliitettä ei voi tulkita automaattisesti (tekstintunnistusta ei ole käytettävissä); lue tiedot kuvasta."));
    tulos.insert("huomiot", huomiot);
    valmis.data = tulos;
    return valmis;
}

/** Tekstimuotoinen liite (txt, csv, xml, json, TITO) */
McpTulos kasitteleTeksti(const QByteArray& data, QJsonObject tulos, const LiiteAsetukset& a)
{
    QJsonArray huomiot;
    tulos.insert("tyyppi", QStringLiteral("teksti"));
    QString teksti = dekoodaaTeksti(data);
    if( teksti.length() > TEKSTITIEDOSTO_ENINTAAN) {
        huomiot.append(QStringLiteral("Teksti katkaistiin %1 merkkiin (%2 merkistä).").arg(TEKSTITIEDOSTO_ENINTAAN).arg(teksti.length()));
        teksti = teksti.left(TEKSTITIEDOSTO_ENINTAAN);
    }
    if( a.teksti)
        tulos.insert("teksti", teksti);

    if( a.tulkitse == "tiliote") {
        if( data.startsWith("T00322100")) {
            QVariantMap map;
            try {
                map = Tuonti::TitoTuonti::tuo(data);
            } catch (...) {
                map.clear();
            }
            QJsonObject tulkinta = tilioteTulkintaJson(map);
            tulkinta.insert("muoto", QStringLiteral("TITO"));
            tulos.insert("tulkinta", tulkinta);
        } else {
            tulos.insert("tulkinta", QJsonObject{
                {"onnistui", false},
                {"huomio", QStringLiteral("Automaattinen tulkinta tukee vain konekielistä TITO-tiliotetta ja PDF-tiliotteita. "
                                          "Lue CSV-tiliotteen tapahtumat tekstistä.")}
            });
        }
    } else if( a.tulkitse == "lasku") {
        tulos.insert("tulkinta", QJsonObject{
            {"onnistui", false},
            {"huomio", QStringLiteral("Laskun automaattinen tulkinta tukee vain PDF-laskuja. Lue tiedot tekstistä "
                                      "(esim. Finvoice-XML:n kentät).")}
        });
    }
    if( a.kuvat)
        huomiot.append(QStringLiteral("Tekstiliitteestä ei muodosteta kuvia."));
    if( !huomiot.isEmpty())
        tulos.insert("huomiot", huomiot);
    return McpTulos::ok(tulos);
}

/** Onko mime-tyyppi tekstimuotoinen */
bool onkoTekstia(const QMimeType& tyyppi, const QString& mime, const QByteArray& data)
{
    if( data.startsWith("T00322100"))
        return true;
    if( mime.startsWith("text/") || mime.contains("xml") || mime.contains("json") || mime.contains("csv"))
        return true;
    if( tyyppi.isValid() && (tyyppi.inherits(QStringLiteral("text/plain")) || tyyppi.inherits(QStringLiteral("application/xml"))))
        return true;
    return false;
}

/** Käsittelee ladatun liitteen sisällön */
McpTulos kasitteleLiite(const QByteArray& data, const LiitteenTiedot& tiedot, const LiiteAsetukset& asetukset)
{
    QMimeDatabase mimeKanta;
    const QMimeType tunnistettu = mimeKanta.mimeTypeForFileNameAndData(tiedot.nimi, data);
    QString mime = tiedot.mime.trimmed().toLower();
    if( mime.isEmpty() || mime == "application/octet-stream")
        mime = tunnistettu.name();

    QJsonObject tulos;
    tulos.insert("liite_id", tiedot.id);
    if( tiedot.tositeId)
        tulos.insert("tosite_id", tiedot.tositeId);
    if( !tiedot.nimi.isEmpty())
        tulos.insert("nimi", tiedot.nimi);
    if( !tiedot.rooli.isEmpty())
        tulos.insert("rooli", tiedot.rooli);
    tulos.insert("mime", mime);
    tulos.insert("koko", data.size());

    LiiteAsetukset a = asetukset;

    if( data.startsWith("%PDF") || mime == "application/pdf") {
        if( !data.startsWith("%PDF") && !data.contains("%PDF"))
            return McpTulos::epaonnistui(QStringLiteral("Liitteen %1 tyypiksi on merkitty PDF, mutta sisältö ei ole PDF.").arg(tiedot.id));
        return kasittelePdf(data, tulos, a);
    }

    const bool kuvaksi = mime.startsWith("image/");
    if( kuvaksi) {
        if( !a.kuvatAnnettu)
            a.kuvat = true;   // Kuvaliitteestä palautetaan oletuksena kuva
        return kasitteleKuva(data, mime, tulos, a);
    }

    if( onkoTekstia(tunnistettu, mime, data))
        return kasitteleTeksti(data, tulos, a);

    // Viimeinen yritys: ehkä kuva ilman oikeaa mime-tyyppiä
    if( !QImage::fromData(data).isNull()) {
        if( !a.kuvatAnnettu)
            a.kuvat = true;
        return kasitteleKuva(data, tunnistettu.name(), tulos, a);
    }

    tulos.insert("tyyppi", QStringLiteral("muu"));
    tulos.insert("huomiot", QJsonArray{
        QStringLiteral("Liitteen tyyppiä (%1) ei voi lukea tällä työkalulla.").arg(mime)
    });
    return McpTulos::ok(tulos);
}

/** Reitin vastaus tavuiksi (pilvi voi jäsentää JSON-sisällön valmiiksi) */
QByteArray vastausTavuina(const QVariant& vastaus)
{
    if( vastaus.typeId() == QMetaType::QByteArray)
        return vastaus.toByteArray();
    if( vastaus.typeId() == QMetaType::QVariantMap || vastaus.typeId() == QMetaType::QVariantList)
        return QJsonDocument::fromVariant(vastaus).toJson(QJsonDocument::Indented);
    if( vastaus.typeId() == QMetaType::QString)
        return vastaus.toString().toUtf8();
    return vastaus.toByteArray();
}

// ---------------------------------------------------------------------------
// liite
// ---------------------------------------------------------------------------

class LiiteTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("liite"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Lukee tositteen liitteen (esim. PDF-tiliote, -lasku tai kuitti) sisällön. Anna liite_id (tosite- tai "
            "tiliote-työkalun palauttama liitteen id) tai tosite_id ja tarvittaessa indeksi (1 = ensimmäinen liite) "
            "tai nimi. Palauttaa nimen, mime-tyypin, koon tavuina, PDF:stä sivumäärän ja tekstin sivuittain "
            "(oletuksena enintään 10 ensimmäistä sivua; rajaa parametrilla sivut, esim. \"1-3\"). "
            "kuvat=true palauttaa PDF:n sivut kuvina (enintään 5 sivua ja noin 3 Mt kerralla) – käytä, jos PDF on "
            "skannattu eikä siinä ole tekstiä tai jos ulkoasu on tärkeä. Kuvaliitteet (JPEG, PNG) palautetaan "
            "oletuksena kuvana. Tekstimuotoiset liitteet (txt, csv, xml, TITO) palautetaan tekstinä. "
            "tulkitse=\"tiliote\" jäsentää tiliotteen Kitsaksen omalla tuojalla (IBAN, kausi, tapahtumat: pvm, summa "
            "(+ tilille, − tililtä), saaja/maksaja, viite, arkistotunnus, selite); tulkitse=\"lasku\" poimii PDF-laskusta "
            "summan, eräpäivän, viitteen, laskunumeron, IBANin ja kumppanin. Automaattinen tulkinta voi olla "
            "puutteellinen – tarkista se tekstistä.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type": "object",
            "properties": {
                "liite_id": {"type": "integer", "description": "Liitteen id (tosite-työkalun liitteet[].id tai tiliote-työkalun liitteet[].liite_id)."},
                "tosite_id": {"type": "integer", "description": "Tositteen id. Jos liite_id puuttuu, luetaan tämän tositteen liite (indeksi tai nimi; oletus ensimmäinen). Jos myös liite_id on annettu, tositteelta haetaan liitteen nimi ja tyyppi."},
                "indeksi": {"type": "integer", "description": "Monesko tositteen liite luetaan (1 = ensimmäinen). Käytetään tosite_id:n kanssa."},
                "nimi": {"type": "string", "description": "Luettavan liitteen tiedostonimi tai sen osa (kirjainkoolla ei väliä). Käytetään tosite_id:n kanssa."},
                "sivut": {"type": "string", "description": "PDF:n sivut, esim. \"1-3\", \"2\", \"1,3,5-6\" tai \"4-\" (sivulta 4 loppuun). Oletus: sivut 1–10."},
                "kuvat": {"type": "boolean", "description": "Palautetaanko PDF:n sivut kuvina (oletus false; kuvaliitteille oletus true). Enintään 5 sivua ja noin 3 Mt kerralla."},
                "dpi": {"type": "integer", "description": "PDF-sivujen renderöintitarkkuus kuville (60–200, oletus 130)."},
                "kuvamuoto": {"type": "string", "enum": ["jpeg", "png"], "description": "Renderöityjen sivujen kuvamuoto (oletus jpeg; png on terävämpi mutta suurempi)."},
                "teksti": {"type": "boolean", "description": "Palautetaanko teksti (oletus true). false säästää tilaa, kun tarvitaan vain kuvat tai tulkinta."},
                "tulkitse": {"type": "string", "enum": ["tiliote", "lasku"], "description": "Jäsennetäänkö liite tiliotteena (PDF tai TITO) tai laskuna (PDF) Kitsaksen tuojalla. Valinnainen."}
            }
        })json");
    }

    qlonglong oikeus() const override { return YhteysModel::TOSITE_SELAUS; }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        LiiteAsetukset a;
        a.sivuvalinta = parametrit.value("sivut").toVariant().toString().trimmed();
        a.kuvatAnnettu = annettu(parametrit, "kuvat");
        a.kuvat = totuus(parametrit, "kuvat", false);
        a.teksti = totuus(parametrit, "teksti", true);
        if( annettu(parametrit, "dpi")) {
            qlonglong dpi = 0;
            if( !kokonaisluku(parametrit.value("dpi"), dpi)) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin dpi pitää olla kokonaisluku (60–200).")));
                return;
            }
            a.dpi = static_cast<int>(std::clamp<qlonglong>(dpi, DPI_MIN, DPI_MAX));
        }
        const QString kuvamuoto = parametrit.value("kuvamuoto").toString().trimmed().toLower();
        if( !kuvamuoto.isEmpty() && kuvamuoto != "jpeg" && kuvamuoto != "jpg" && kuvamuoto != "png") {
            valmis(McpTulos::epaonnistui(QStringLiteral("Tuntematon kuvamuoto '%1'. Sallitut: jpeg, png.").arg(kuvamuoto)));
            return;
        }
        a.jpeg = kuvamuoto != "png";
        a.tulkitse = parametrit.value("tulkitse").toString().trimmed().toLower();
        if( !a.tulkitse.isEmpty() && a.tulkitse != "tiliote" && a.tulkitse != "lasku" && a.tulkitse != "ei") {
            valmis(McpTulos::epaonnistui(QStringLiteral("Tuntematon tulkitse-arvo '%1'. Sallitut: tiliote, lasku.").arg(a.tulkitse)));
            return;
        }
        if( a.tulkitse == "ei")
            a.tulkitse.clear();

        // Tunnisteet
        qlonglong liiteId = 0;
        qlonglong tositeId = 0;
        if( annettu(parametrit, "liite_id")) {
            if( !kokonaisluku(parametrit.value("liite_id"), liiteId) || liiteId <= 0 || liiteId > INT_MAX) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin liite_id pitää olla liitteen id (positiivinen kokonaisluku).")));
                return;
            }
        }
        if( annettu(parametrit, "tosite_id")) {
            if( !kokonaisluku(parametrit.value("tosite_id"), tositeId) || tositeId <= 0 || tositeId > INT_MAX) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin tosite_id pitää olla tositteen id (positiivinen kokonaisluku).")));
                return;
            }
        }
        if( !liiteId && !tositeId) {
            valmis(McpTulos::epaonnistui(QStringLiteral("Anna liite_id tai tosite_id (ja tarvittaessa indeksi tai nimi). "
                                                        "Liitteiden id:t saat työkaluilla tosite ja tiliote.")));
            return;
        }
        qlonglong indeksi = 0;
        if( annettu(parametrit, "indeksi")) {
            if( !kokonaisluku(parametrit.value("indeksi"), indeksi) || indeksi < 1 || indeksi > 10000) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Parametrin indeksi pitää olla liitteen järjestysnumero (1 = ensimmäinen).")));
                return;
            }
        }
        const QString nimiHaku = parametrit.value("nimi").toString().trimmed();

        if( !tositeId) {
            LiitteenTiedot tiedot;
            tiedot.id = static_cast<int>(liiteId);
            lataaJaKasittele(tiedot, a, valmis);
            return;
        }

        const int tId = static_cast<int>(tositeId);
        const int lId = static_cast<int>(liiteId);
        const int haettavaIndeksi = static_cast<int>(indeksi);
        McpKutsu::hae(QStringLiteral("/tositteet/%1").arg(tId), McpKutsu::Attribuutit(),
            [valmis, a, tId, lId, haettavaIndeksi, nimiHaku](const QVariant& vastaus) {
                const QVariantMap tosite = vastaus.toMap();
                if( tosite.isEmpty() || !tosite.value("id").toInt()) {
                    valmis(McpTulos::epaonnistui(QStringLiteral("Tositetta id:llä %1 ei löytynyt.").arg(tId)));
                    return;
                }
                const QVariantList liitteet = tosite.value("liitteet").toList();
                QStringList kuvaukset;
                for(int i = 0; i < liitteet.size(); i++) {
                    const QVariantMap l = liitteet.at(i).toMap();
                    kuvaukset.append(QStringLiteral("%1: %2 (id %3)").arg(i + 1).arg(l.value("nimi").toString()).arg(l.value("id").toInt()));
                }
                if( liitteet.isEmpty() && !lId) {
                    valmis(McpTulos::epaonnistui(QStringLiteral("Tositteella %1 ei ole liitteitä.").arg(tId)));
                    return;
                }

                int valittu = -1;
                if( lId) {
                    for(int i = 0; i < liitteet.size(); i++)
                        if( liitteet.at(i).toMap().value("id").toInt() == lId)
                            valittu = i;
                } else if( haettavaIndeksi > 0) {
                    if( haettavaIndeksi > liitteet.size()) {
                        valmis(McpTulos::epaonnistui(QStringLiteral("Tositteella %1 on vain %2 liitettä: %3")
                                                         .arg(tId).arg(liitteet.size()).arg(kuvaukset.join(QStringLiteral(", ")))));
                        return;
                    }
                    valittu = haettavaIndeksi - 1;
                } else if( !nimiHaku.isEmpty()) {
                    QList<int> osumat;
                    for(int i = 0; i < liitteet.size(); i++) {
                        const QString nimi = liitteet.at(i).toMap().value("nimi").toString();
                        if( nimi.compare(nimiHaku, Qt::CaseInsensitive) == 0) {
                            osumat = {i};
                            break;
                        }
                        if( nimi.contains(nimiHaku, Qt::CaseInsensitive))
                            osumat.append(i);
                    }
                    if( osumat.isEmpty()) {
                        valmis(McpTulos::epaonnistui(QStringLiteral("Tositteella %1 ei ole liitettä nimellä '%2'. Liitteet: %3")
                                                         .arg(tId).arg(nimiHaku, kuvaukset.join(QStringLiteral(", ")))));
                        return;
                    }
                    if( osumat.size() > 1) {
                        valmis(McpTulos::epaonnistui(QStringLiteral("Nimellä '%1' löytyi useita liitteitä; tarkenna nimeä tai käytä indeksiä. Liitteet: %2")
                                                         .arg(nimiHaku, kuvaukset.join(QStringLiteral(", ")))));
                        return;
                    }
                    valittu = osumat.first();
                } else {
                    valittu = 0;
                }

                LiitteenTiedot tiedot;
                tiedot.tositeId = tId;
                if( valittu >= 0) {
                    const QVariantMap l = liitteet.at(valittu).toMap();
                    tiedot.id = l.value("id").toInt();
                    tiedot.nimi = l.value("nimi").toString();
                    tiedot.mime = l.value("tyyppi").toString();
                    tiedot.rooli = l.value("roolinimi").toString();
                } else {
                    // liite_id annettu, mutta se ei ole tämän tositteen liite: luetaan silti ilman metatietoja
                    tiedot.id = lId;
                    tiedot.tositeId = 0;
                }
                if( !tiedot.id) {
                    valmis(McpTulos::epaonnistui(QStringLiteral("Tositteen %1 liitteellä ei ole id:tä.").arg(tId)));
                    return;
                }
                LiiteTyokalu::lataaJaKasittele(tiedot, a, valmis, liitteet.size());
            },
            [valmis](const QString& virhe) {
                valmis(McpTulos::epaonnistui(virhe));
            });
    }

    static void lataaJaKasittele(const LiitteenTiedot& tiedot, const LiiteAsetukset& a, McpValmis valmis, int liitteita = -1)
    {
        McpKutsu::hae(QStringLiteral("/liitteet/%1").arg(tiedot.id), McpKutsu::Attribuutit(),
            [valmis, tiedot, a, liitteita](const QVariant& vastaus) {
                const QByteArray data = vastausTavuina(vastaus);
                if( data.isEmpty()) {
                    valmis(McpTulos::epaonnistui(QStringLiteral("Liitettä %1 ei löytynyt tai se on tyhjä.").arg(tiedot.id)));
                    return;
                }
                McpTulos tulos = kasitteleLiite(data, tiedot, a);
                if( tulos.onnistui() && liitteita > 1 && tulos.data.isObject()) {
                    QJsonObject obj = tulos.data.toObject();
                    obj.insert("tositteen_liitteita", liitteita);
                    tulos.data = obj;
                }
                valmis(tulos);
            },
            [valmis, tiedot](const QString& virhe) {
                valmis(McpTulos::epaonnistui(QStringLiteral("Liitteen %1 lataus epäonnistui: %2").arg(tiedot.id).arg(virhe)));
            });
    }
};

} // namespace

void rekisteroiLiiteTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new LiiteTyokalu);
}
