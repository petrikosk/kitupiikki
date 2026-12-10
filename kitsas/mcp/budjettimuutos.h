/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef BUDJETTIMUUTOS_H
#define BUDJETTIMUUTOS_H

#include <QDate>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <functional>

/**
 * @brief Budjetin muutoksen laskenta ja validointi (puhdas logiikka, ei I/O:ta).
 *
 * Budjetin tietomalli on sama kuin reitillä /budjetti/{alkupvm}?kohdennukset:
 *   { "kohdennusId": { "tilinumero": euro } }
 *
 * ETUMERKIT: budjetti tallennetaan samalla etumerkillä kuin /saldot palauttaa
 * tulostilien saldot (kredit - debet): tulot POSITIIVISINA ja menot NEGATIIVISINA.
 * Kitsaksen budjetti-ikkuna näyttää kaikkien rivien summan "budjetoituna tuloksena",
 * ja budjettivertailuraportti vertaa budjettia suoraan /saldot-toteumaan
 * (ero = toteutunut - budjetti, toteuma-% = toteutunut / budjetti).
 *
 * Käyttö:
 *   BudjettiMuutos m;                       // tilit ja kohdennukset kp():stä
 *   m.asetaKausi(kausi.alkaa(), kausi.paattyy());
 *   if( m.laske(nykyinen, rivit, BudjettiMuutos::Yhdista) ) {
 *       kpk(..., PUT)->kysy( m.uusiBudjetti() );
 *   }
 *
 * Testeissä tilien ja kohdennusten haku voidaan korvata omilla funktioilla.
 */
class BudjettiMuutos
{
public:
    enum Tila { Yhdista, Korvaa };

    /** (kohdennus, tili) */
    using Avain = QPair<int,int>;
    /** Budjetti sentteinä; nollarivejä ei säilytetä */
    using Sentit = QMap<Avain, qlonglong>;

    struct TiliTieto {
        bool loytyy = false;
        bool tulostili = false;
        bool tulo = false;
        bool meno = false;
        bool piilotettu = false;
        QString nimi;
    };

    struct KohdennusTieto {
        bool loytyy = false;
        bool merkkaus = false;
        QString nimi;
        QDate alkaa;
        QDate paattyy;
    };

    using TiliHaku = std::function<TiliTieto(int)>;
    using KohdennusHaku = std::function<KohdennusTieto(int)>;

    struct Muutos {
        int tili = 0;
        QString tilinNimi;
        int kohdennus = 0;
        QString kohdennuksenNimi;
        qlonglong vanha = 0;
        qlonglong uusi = 0;
        qlonglong erotus() const { return uusi - vanha; }
    };

    /** Summat sentteinä samalla etumerkillä kuin budjetissa (menot yleensä negatiivisia) */
    struct Summat {
        qlonglong tulot = 0;
        qlonglong menot = 0;
        qlonglong muut = 0;     // tulostilit, jotka eivät ole tulo- eivätkä menotilejä
        qlonglong tulos() const { return tulot + menot + muut; }
    };

    /** Tyhjät hakufunktiot korvataan auki olevan kirjanpidon (kp()) tiedoilla */
    explicit BudjettiMuutos(TiliHaku tilit = TiliHaku(), KohdennusHaku kohdennukset = KohdennusHaku());

    /** Tilikausi kohdennusten voimassaolon tarkastukseen (valinnainen) */
    void asetaKausi(const QDate& alkaa, const QDate& paattyy);

    /**
     * @brief Laskee uuden budjetin.
     * @param nykyinen Nykyinen budjetti muodossa {kohdennus: {tili: euro}}
     * @param rivit Muutosrivit [{tili, kohdennus (oletus 0), euro}]; muut avaimet ohitetaan
     * @param tila Yhdista: rivit korvaavat vain samat tili+kohdennus-parit, euro 0 poistaa rivin.
     *             Korvaa: uusi budjetti koostuu pelkästään annetuista riveistä.
     * @return true, jos virheitä ei ollut
     */
    bool laske(const QVariantMap& nykyinen, const QVariantList& rivit, Tila tila);

    bool onnistui() const { return virheet_.isEmpty(); }
    QStringList virheet() const { return virheet_; }
    QStringList varoitukset() const { return varoitukset_; }

    /** Muuttuneet rivit (kohdennus, tili -järjestyksessä) */
    QList<Muutos> muutokset() const { return muutokset_; }
    bool onkoMuutoksia() const { return !muutokset_.isEmpty(); }

    Summat summatEnnen() const { return summat(vanha_); }
    Summat summatJalkeen() const { return summat(uusi_); }

    Sentit vanhaBudjetti() const { return vanha_; }
    Sentit uusiSentteina() const { return uusi_; }
    /** Uusi budjetti PUT-muodossa {"kohdennus": {"tili": euro}}, nollarivit pois */
    QVariantMap uusiBudjetti() const { return budjetiksi(uusi_); }

    /** Summat sentteinä tilien tulo/meno-jaolla */
    Summat summat(const Sentit& budjetti) const;

    /** {muutokset:[...], summat:{ennen,jalkeen}, virheet, varoitukset} */
    QJsonObject json() const;
    static QJsonObject muutosJson(const Muutos& muutos);
    static QJsonObject summatJson(const Summat& summat);

    static bool tulkitseTila(const QString& teksti, Tila& tila);
    static QString tilaTekstina(Tila tila);

    /** Budjetti (QVariantMap) sentteinä; virheelliset arvot lisätään virhelistaan */
    static Sentit sentteina(const QVariantMap& budjetti, QStringList* virheet = nullptr);
    static QVariantMap budjetiksi(const Sentit& sentit);
    /** Euromäärä (luku tai merkkijono "1 234,50") sentteinä; false jos ei kelvollinen luku */
    static bool euroSenteiksi(const QVariant& arvo, qlonglong& sentit);
    static double euroina(qlonglong sentit) { return sentit / 100.0; }

    /** Hakufunktiot auki olevasta kirjanpidosta */
    static TiliHaku kirjanpidonTilit();
    static KohdennusHaku kirjanpidonKohdennukset();

private:
    static bool tulkitseKokonaisluku(const QVariant& arvo, int& luku);

    TiliHaku tilit_;
    KohdennusHaku kohdennukset_;
    QDate kausiAlkaa_;
    QDate kausiPaattyy_;

    Sentit vanha_;
    Sentit uusi_;
    QList<Muutos> muutokset_;
    QStringList virheet_;
    QStringList varoitukset_;
};

#endif // BUDJETTIMUUTOS_H
