/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/

/*
 * Kirjanpidon perustietojen työkalut:
 *   kirjanpito_tiedot, tilikaudet, tilit, kohdennukset
 *
 * Nämä lukevat Kitsaksen välimuistissa olevia malleja (kp()->tilit() jne.),
 * joten reittikutsuja ei tarvita ja valmis() kutsutaan synkronisesti.
 */

#include "mcp/mcptyokalu.h"
#include "mcp/mcpapu.h"

#include "db/kirjanpito.h"
#include "db/asetusmodel.h"
#include "db/tilikausimodel.h"
#include "db/tilimodel.h"
#include "db/tili.h"
#include "db/tilityyppimodel.h"
#include "db/kohdennusmodel.h"
#include "db/kohdennus.h"
#include "db/yhteysmodel.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>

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

/** Totuusarvo parametrista (hyväksyy myös merkkijonot "true"/"false"/"1"/"0") */
bool totuus(const QJsonObject& parametrit, const QString& avain, bool oletus, bool* ok = nullptr)
{
    if( ok ) *ok = true;
    const QJsonValue arvo = parametrit.value(avain);
    if( arvo.isUndefined() || arvo.isNull())
        return oletus;
    if( arvo.isBool())
        return arvo.toBool();
    if( arvo.isDouble())
        return arvo.toDouble() != 0.0;
    if( arvo.isString()) {
        const QString s = arvo.toString().trimmed().toLower();
        if( s.isEmpty()) return oletus;
        if( s == "true" || s == "1" || s == "kylla" || s == "kyllä") return true;
        if( s == "false" || s == "0" || s == "ei") return false;
    }
    if( ok ) *ok = false;
    return oletus;
}

/** Sivutusparametrit; palauttaa false ja virheen, jos arvo on negatiivinen tai ei luku */
bool sivutus(const QJsonObject& parametrit, int oletusRaja, int maksimiRaja,
             int& siirtyma, int& raja, QString& virhe)
{
    const QJsonValue r = parametrit.value("raja");
    const QJsonValue s = parametrit.value("siirtyma");
    if( !r.isUndefined() && !r.isNull() && !(r.isDouble() || r.isString())) {
        virhe = QObject::tr("Parametrin raja pitää olla kokonaisluku.");
        return false;
    }
    if( !s.isUndefined() && !s.isNull() && !(s.isDouble() || s.isString())) {
        virhe = QObject::tr("Parametrin siirtyma pitää olla kokonaisluku.");
        return false;
    }
    const int rajaArvo = r.isString() ? r.toString().toInt() : r.toInt(oletusRaja);
    const int siirtymaArvo = s.isString() ? s.toString().toInt() : s.toInt(0);
    if( rajaArvo < 0 || siirtymaArvo < 0) {
        virhe = QObject::tr("Parametrit raja ja siirtyma eivät voi olla negatiivisia.");
        return false;
    }
    raja = (r.isUndefined() || r.isNull()) ? oletusRaja : qMin(rajaArvo, maksimiRaja);
    if( raja == 0) raja = oletusRaja;
    siirtyma = siirtymaArvo;
    return true;
}

QString tilinLuonne(const Tili* tili)
{
    if( tili->otsikkotaso() > 0)
        return QStringLiteral("otsikko");
    if( tili->onko(TiliLaji::VASTAAVAA))
        return QStringLiteral("vastaavaa");
    if( tili->onko(TiliLaji::VASTATTAVAA))
        return QStringLiteral("vastattavaa");
    if( tili->onko(TiliLaji::TULO))
        return QStringLiteral("tulo");
    if( tili->onko(TiliLaji::MENO))
        return QStringLiteral("meno");
    if( tili->onko(TiliLaji::TASE))
        return QStringLiteral("tase");
    if( tili->onko(TiliLaji::TULOS))
        return QStringLiteral("tulos");
    return QStringLiteral("tuntematon");
}

QString tilinTila(int tila)
{
    switch (tila) {
    case Tili::TILI_PIILOSSA: return QStringLiteral("piilossa");
    case Tili::TILI_KAYTOSSA: return QStringLiteral("käytössä");
    case Tili::TILI_SUOSIKKI: return QStringLiteral("suosikki");
    default: return QStringLiteral("käytössä");
    }
}

QString alvlajinNimi(int alvlaji)
{
    switch (alvlaji) {
    case 0: return QStringLiteral("ei alv-käsittelyä");
    case 11: return QStringLiteral("myynnit netto (verollinen myynti)");
    case 12: return QStringLiteral("myynnit brutto");
    case 13: return QStringLiteral("marginaaliverotettu myynti");
    case 14: return QStringLiteral("yhteisömyynti, tavarat");
    case 15: return QStringLiteral("yhteisömyynti, palvelut");
    case 16: return QStringLiteral("rakennuspalveluiden myynti (käännetty verovelvollisuus)");
    case 18: return QStringLiteral("maksuperusteinen myynti");
    case 19: return QStringLiteral("veroton myynti (alv 0 %)");
    case 21: return QStringLiteral("ostot netto (vähennettävä alv)");
    case 22: return QStringLiteral("ostot brutto");
    case 23: return QStringLiteral("marginaaliverotetut ostot");
    case 24: return QStringLiteral("yhteisöhankinnat, tavarat");
    case 25: return QStringLiteral("yhteisöhankinnat, palvelut");
    case 26: return QStringLiteral("rakennuspalveluiden osto (käännetty verovelvollisuus)");
    case 27: return QStringLiteral("tavaroiden maahantuonti EU:n ulkopuolelta");
    case 28: return QStringLiteral("maksuperusteiset ostot");
    case 29: return QStringLiteral("palveluiden maahantuonti EU:n ulkopuolelta");
    case 51: return QStringLiteral("ennakkolasku, myynti");
    case 100: return QStringLiteral("alv-kirjaus");
    case 200: return QStringLiteral("alv-vähennys");
    case 400: return QStringLiteral("maksuperusteinen kohdentamaton alv");
    case 900: return QStringLiteral("maksettava alv");
    case 901: return QStringLiteral("alv-tilitys");
    case 927: return QStringLiteral("maahantuonnin vero");
    case 932: return QStringLiteral("vähennyskelvoton alv");
    default: return QString();
    }
}

QString kohdennusTyyppi(int tyyppi)
{
    switch (tyyppi) {
    case Kohdennus::KUSTANNUSPAIKKA: return QStringLiteral("kustannuspaikka");
    case Kohdennus::PROJEKTI: return QStringLiteral("projekti");
    case Kohdennus::MERKKAUS: return QStringLiteral("merkkaus");
    default: return QStringLiteral("yleinen");
    }
}

// ---------------------------------------------------------------------------
// kirjanpito_tiedot
// ---------------------------------------------------------------------------

class KirjanpitoTiedotTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("kirjanpito_tiedot"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Palauttaa Kitsaksessa parhaillaan auki olevan kirjanpidon perustiedot: "
            "organisaation nimi, y-tunnus, tallennustapa (pilvi tai paikallinen tiedosto), "
            "kirjanpidon nykyinen päivämäärä (harjoituskirjanpidossa harjoituspäivä), "
            "päivä, johon asti tilit on päätetty (tilit_paatetty; sitä aiemmat kaudet ovat lukittuja), "
            "tilikaudet (alkaa, loppuu, tunnus, lukittu), nykyinen tilikausi, onko kyseessä "
            "harjoituskirjanpito sekä käyttäjän oikeudet (tositteiden selaus, raportit, budjetti, tilinpäätös). "
            "Kutsu tämä ensimmäiseksi, jotta tiedät mikä kirjanpito on auki ja mitkä tilikaudet ovat olemassa.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({"type":"object","properties":{},"additionalProperties":false})json");
    }

    void suorita(const QJsonObject& /*parametrit*/, McpValmis valmis) override
    {
        if( !kirjanpitoAuki()) {
            valmis(McpTulos::epaonnistui(eiKirjanpitoa()));
            return;
        }

        Kirjanpito* kirjanpito = kp();
        AsetusModel* asetukset = kirjanpito->asetukset();
        YhteysModel* yhteys = kirjanpito->yhteysModel();

        QJsonArray kaudet;
        TilikausiModel* tilikaudet = kirjanpito->tilikaudet();
        for(int i = 0; i < tilikaudet->rowCount(); i++)
            kaudet.append(McpApu::tilikausiJson(tilikaudet->tilikausiIndeksilla(i)));

        const QDate tanaan = kirjanpito->paivamaara();
        const Tilikausi nykyinen = tilikaudet->tilikausiPaivalle(tanaan);
        const QDate paatetty = kirjanpito->tilitpaatetty();

        QJsonObject oikeudet{
            {"tositteiden_selaus", yhteys->onkoOikeutta(YhteysModel::TOSITE_SELAUS)},
            {"raportit", yhteys->onkoOikeutta(YhteysModel::RAPORTIT)},
            {"budjetti", yhteys->onkoOikeutta(YhteysModel::BUDJETTI)},
            {"tilinpaatos", yhteys->onkoOikeutta(YhteysModel::TILINPAATOS)}
        };

        QJsonObject tulos{
            {"nimi", asetukset->nimi()},
            {"ytunnus", asetukset->ytunnus()},
            {"tallennus", kirjanpito->onkoPilvessa() ? QStringLiteral("pilvi") : QStringLiteral("paikallinen")},
            {"paivamaara", tanaan.toString(Qt::ISODate)},
            {"tilit_paatetty", paatetty.isValid() ? QJsonValue(paatetty.toString(Qt::ISODate)) : QJsonValue()},
            {"harjoitus", kirjanpito->onkoHarjoitus()},
            {"tilikaudet", kaudet},
            {"nykyinen_tilikausi", nykyinen.alkaa().isValid() ? QJsonValue(McpApu::tilikausiJson(nykyinen)) : QJsonValue()},
            {"oikeudet", oikeudet}
        };
        const QString uid = asetukset->uid();
        if( !uid.isEmpty())
            tulos.insert("tunniste", uid);

        valmis(McpTulos::ok(tulos));
    }
};

// ---------------------------------------------------------------------------
// tilikaudet
// ---------------------------------------------------------------------------

class TilikaudetTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tilikaudet"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Listaa kirjanpidon kaikki tilikaudet vanhimmasta uusimpaan. Jokaisesta kaudesta palautetaan "
            "alkaa ja loppuu (ISO-päivämäärät), tunnus, lukittu (true, jos kausi on päätetty eikä sitä voi muuttaa), "
            "nykyinen (true, jos kirjanpidon nykyinen päivä osuu kaudelle) sekä Kitsaksen tallentamat "
            "tunnusluvut euroina: tulos, liikevaihto ja tase (taseen loppusumma). Tunnusluvut päivittyvät "
            "Kitsaksessa tilikausiluetteloon, ja niitä voi käyttää yleiskuvaan; tarkat luvut saat työkalulla saldot.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({"type":"object","properties":{},"additionalProperties":false})json");
    }

    void suorita(const QJsonObject& /*parametrit*/, McpValmis valmis) override
    {
        if( !kirjanpitoAuki()) {
            valmis(McpTulos::epaonnistui(eiKirjanpitoa()));
            return;
        }

        const QDate tanaan = kp()->paivamaara();
        TilikausiModel* tilikaudet = kp()->tilikaudet();
        QJsonArray kaudet;
        for(int i = 0; i < tilikaudet->rowCount(); i++) {
            const Tilikausi kausi = tilikaudet->tilikausiIndeksilla(i);
            QJsonObject olio = McpApu::tilikausiJson(kausi);
            olio.insert("nykyinen", kausi.kuuluuko(tanaan));
            olio.insert("tulos", McpApu::sentitEuroiksi(kausi.tulos()));
            olio.insert("liikevaihto", McpApu::sentitEuroiksi(kausi.liikevaihto()));
            olio.insert("tase", McpApu::sentitEuroiksi(kausi.tase()));
            kaudet.append(olio);
        }

        const QDate paatetty = kp()->tilitpaatetty();
        QJsonObject tulos{
            {"tilikaudet", kaudet},
            {"paivamaara", tanaan.toString(Qt::ISODate)},
            {"tilit_paatetty", paatetty.isValid() ? QJsonValue(paatetty.toString(Qt::ISODate)) : QJsonValue()}
        };
        valmis(McpTulos::ok(tulos));
    }
};

// ---------------------------------------------------------------------------
// tilit
// ---------------------------------------------------------------------------

class TilitTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("tilit"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Palauttaa kirjanpidon tilikartan (tilit numerojärjestyksessä). Jokaisesta tilistä: numero, nimi, "
            "tyyppikoodi (esim. A=vastaavaa, ARP=pankkitili, B=vastattavaa, BS=velat, C=tulot, CL=liikevaihtotulo, "
            "D=menot, DP=poistot, H1..Hn=otsikkotaso), tyyppi (tyyppikoodin kuvaus), luonne selkokielisenä "
            "(vastaavaa, vastattavaa, tulo, meno tai otsikko), tila (käytössä/suosikki/piilossa) sekä "
            "alvlaji, alvlaji_nimi ja alvprosentti, jos tilille on asetettu oletus-alv. "
            "Poistokelpoisen omaisuuden tileillä (tyyppikoodi AP...) lisäksi poisto {poistotili, poistotili_nimi, "
            "tapa (tasapoisto|menojaannospoisto), poistoaika_kk ja poistoaika_vuotta tai prosentti}; "
            "poistotili null = poistotiliä ei ole asetettu. "
            "Suodata parametreilla haku (tilinumeron alku tai nimen osa) ja tyyppi (tyyppikoodin alku). "
            "Tulos on sivutettu: {rivit, yhteensa, siirtyma, raja, lisaa}; jos lisaa=true, hae seuraava sivu "
            "kasvattamalla siirtymää.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type":"object",
            "properties":{
                "haku":{"type":"string","description":"Hakuehto: tilinumeron alku (esim. \"19\" löytää tilit 1900-1999) tai osa tilin nimestä (kirjainkoko ei merkitse, esim. \"pankki\"). Tyhjä = kaikki tilit."},
                "tyyppi":{"type":"string","description":"Tyyppikoodin alku: \"A\" vastaavaa, \"B\" vastattavaa, \"C\" tulot, \"D\" menot, \"ARP\" pankkitilit, \"CL\" liikevaihtotulot jne. Tyhjä = kaikki tyypit."},
                "vain_kaytossa":{"type":"boolean","default":true,"description":"true (oletus): piilotetut tilit jätetään pois. false: palautetaan myös piilotetut tilit."},
                "otsikot":{"type":"boolean","default":false,"description":"true: mukana myös tilikartan otsikkorivit (tyyppikoodi H1, H2...). Oletus false: vain varsinaiset tilit."},
                "raja":{"type":"integer","minimum":1,"maximum":2000,"default":500,"description":"Palautettavien rivien enimmäismäärä (oletus 500, enintään 2000)."},
                "siirtyma":{"type":"integer","minimum":0,"default":0,"description":"Montako ensimmäistä osumaa ohitetaan (sivutus). Oletus 0."}
            },
            "additionalProperties":false
        })json");
    }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        if( !kirjanpitoAuki()) {
            valmis(McpTulos::epaonnistui(eiKirjanpitoa()));
            return;
        }

        const QJsonValue hakuArvo = parametrit.value("haku");
        const QJsonValue tyyppiArvo = parametrit.value("tyyppi");
        if( !hakuArvo.isUndefined() && !hakuArvo.isNull() && !hakuArvo.isString() && !hakuArvo.isDouble()) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrin haku pitää olla merkkijono.")));
            return;
        }
        if( !tyyppiArvo.isUndefined() && !tyyppiArvo.isNull() && !tyyppiArvo.isString()) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrin tyyppi pitää olla merkkijono, esim. \"C\" tai \"D\".")));
            return;
        }

        const QString haku = hakuArvo.isDouble()
                ? QString::number(hakuArvo.toInt())
                : hakuArvo.toString().trimmed();
        const QString tyyppi = tyyppiArvo.toString().trimmed().toUpper();

        bool ok1 = true, ok2 = true;
        const bool vainKaytossa = totuus(parametrit, "vain_kaytossa", true, &ok1);
        const bool otsikot = totuus(parametrit, "otsikot", false, &ok2);
        if( !ok1 || !ok2) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrien vain_kaytossa ja otsikot pitää olla totuusarvoja (true/false).")));
            return;
        }

        int siirtyma = 0, raja = 500;
        QString virhe;
        if( !sivutus(parametrit, 500, 2000, siirtyma, raja, virhe)) {
            valmis(McpTulos::epaonnistui(virhe));
            return;
        }

        TiliModel* tilit = kp()->tilit();
        QJsonArray kaikki;
        for(int i = 0; i < tilit->rowCount(); i++) {
            const Tili* tili = tilit->tiliPIndeksilla(i);
            if( !tili )
                continue;

            const bool otsikko = tili->otsikkotaso() > 0;
            if( otsikko && !otsikot)
                continue;
            if( vainKaytossa && tili->tila() == Tili::TILI_PIILOSSA)
                continue;

            const QString numero = QString::number(tili->numero());
            const QString tilinNimi = tili->nimi();
            if( !haku.isEmpty()
                && !numero.startsWith(haku)
                && !tilinNimi.contains(haku, Qt::CaseInsensitive))
                continue;

            const QString koodi = tili->tyyppiKoodi();
            if( !tyyppi.isEmpty() && !koodi.toUpper().startsWith(tyyppi))
                continue;

            QJsonObject rivi{
                {"numero", tili->numero()},
                {"nimi", tilinNimi},
                {"tyyppikoodi", koodi},
                {"tyyppi", tili->tyyppi().kuvaus()},
                {"luonne", tilinLuonne(tili)},
                {"tila", tilinTila(tili->tila())}
            };
            if( otsikko)
                rivi.insert("otsikkotaso", tili->otsikkotaso());

            const int alvlaji = tili->alvlaji();
            if( alvlaji) {
                rivi.insert("alvlaji", alvlaji);
                const QString alvnimi = alvlajinNimi(alvlaji);
                if( !alvnimi.isEmpty())
                    rivi.insert("alvlaji_nimi", alvnimi);
                rivi.insert("alvprosentti", McpApu::euro(tili->alvprosentti()));
            }

            // Poistokelpoinen omaisuus (APT tasapoisto, APM menojäännöspoisto)
            if( koodi.startsWith("AP")) {
                QJsonObject poisto;
                const int poistotili = tili->luku("poistotili");
                poisto.insert("poistotili", poistotili ? QJsonValue(poistotili) : QJsonValue());
                if( poistotili) {
                    const Tili* pt = tilit->tili(poistotili);
                    if( pt)
                        poisto.insert("poistotili_nimi", pt->nimi());
                }
                if( koodi.startsWith("APT")) {
                    poisto.insert("tapa", QStringLiteral("tasapoisto"));
                    const int kk = tili->luku("tasaerapoisto");
                    poisto.insert("poistoaika_kk", kk);
                    poisto.insert("poistoaika_vuotta", kk / 12.0);
                } else if( koodi.startsWith("APM")) {
                    poisto.insert("tapa", QStringLiteral("menojaannospoisto"));
                    poisto.insert("prosentti", tili->luku("menojaannospoisto"));
                }
                rivi.insert("poisto", poisto);
            }
            kaikki.append(rivi);
        }

        valmis(McpTulos::ok(McpApu::sivuta(kaikki, siirtyma, raja)));
    }
};

// ---------------------------------------------------------------------------
// kohdennukset
// ---------------------------------------------------------------------------

class KohdennuksetTyokalu : public McpTyokalu
{
public:
    QString nimi() const override { return QStringLiteral("kohdennukset"); }

    QString kuvaus() const override
    {
        return QStringLiteral(
            "Listaa kirjanpidon kohdennukset (kustannuspaikat, projektit ja merkkaukset). Jokaisesta: id "
            "(käytä tätä muiden työkalujen kohdennus-parametrina), nimi, tyyppi (yleinen, kustannuspaikka, "
            "projekti tai merkkaus), kuuluu (projektin kustannuspaikan id, 0 = ei) ja kuuluu_nimi, sekä "
            "voimassaolo alkaa/paattyy, jos asetettu. Id 0 on \"Yleinen\" eli kohdentamaton.");
    }

    QJsonObject syoteSkeema() const override
    {
        return mcpSkeema(R"json({
            "type":"object",
            "properties":{
                "tyyppi":{"type":"string","enum":["kustannuspaikka","projekti","merkkaus","yleinen"],"description":"Palauta vain tämän tyyppiset kohdennukset. Tyhjä = kaikki."}
            },
            "additionalProperties":false
        })json");
    }

    void suorita(const QJsonObject& parametrit, McpValmis valmis) override
    {
        if( !kirjanpitoAuki()) {
            valmis(McpTulos::epaonnistui(eiKirjanpitoa()));
            return;
        }

        const QJsonValue tyyppiArvo = parametrit.value("tyyppi");
        if( !tyyppiArvo.isUndefined() && !tyyppiArvo.isNull() && !tyyppiArvo.isString()) {
            valmis(McpTulos::epaonnistui(QObject::tr("Parametrin tyyppi pitää olla merkkijono.")));
            return;
        }
        const QString suodatin = tyyppiArvo.toString().trimmed().toLower();
        if( !suodatin.isEmpty()
            && suodatin != "kustannuspaikka" && suodatin != "projekti"
            && suodatin != "merkkaus" && suodatin != "yleinen") {
            valmis(McpTulos::epaonnistui(
                QObject::tr("Tuntematon kohdennustyyppi '%1'. Sallitut: kustannuspaikka, projekti, merkkaus, yleinen.")
                    .arg(suodatin)));
            return;
        }

        KohdennusModel* model = kp()->kohdennukset();
        const QList<Kohdennus> lista = model->kohdennukset();
        QJsonArray rivit;
        for(const Kohdennus& kohdennus : lista) {
            const QString tyyppi = kohdennusTyyppi(kohdennus.tyyppi());
            if( !suodatin.isEmpty() && tyyppi != suodatin)
                continue;

            QJsonObject rivi{
                {"id", kohdennus.id()},
                {"nimi", kohdennus.nimi()},
                {"tyyppi", tyyppi},
                {"kuuluu", kohdennus.kuuluu()}
            };
            if( kohdennus.kuuluu())
                rivi.insert("kuuluu_nimi", model->kohdennus(kohdennus.kuuluu()).nimi());
            const QDate alkaa = kohdennus.alkaa();
            const QDate paattyy = kohdennus.paattyy();
            if( alkaa.isValid())
                rivi.insert("alkaa", alkaa.toString(Qt::ISODate));
            if( paattyy.isValid())
                rivi.insert("paattyy", paattyy.toString(Qt::ISODate));
            rivit.append(rivi);
        }

        valmis(McpTulos::ok(QJsonObject{
            {"kohdennukset", rivit},
            {"yhteensa", rivit.size()}
        }));
    }
};

} // namespace

void rekisteroiKirjanpitoTyokalut(QList<McpTyokalu*>& lista)
{
    lista.append(new KirjanpitoTiedotTyokalu);
    lista.append(new TilikaudetTyokalu);
    lista.append(new TilitTyokalu);
    lista.append(new KohdennuksetTyokalu);
}
