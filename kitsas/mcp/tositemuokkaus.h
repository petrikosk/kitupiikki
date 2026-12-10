/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef TOSITEMUOKKAUS_H
#define TOSITEMUOKKAUS_H

#include <QDate>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>
#include <functional>
#include <memory>

#include "model/tositevienti.h"
#include "mcp/mcpvahvistusdialogi.h"

class Tosite;
class YhteysModel;

/**
 * @brief Tositteen turvallinen muokkaus MCP:n kirjoittaville työkaluille.
 *
 * Kääre Kitsaksen oman Tosite-luokan päälle, jotta tallennusmuoto on täsmälleen
 * sama kuin käyttöliittymässä ja toimii sekä pilvessä että paikallisessa
 * SQLite-kirjanpidossa (Tosite::tallenna -> PUT/POST /tositteet).
 *
 * Elinkaari:
 *   1. lataa(id) hakee GET /tositteet/{id} ja syöttää raakadatan Tosite::lataa(QVariantMap):lle
 *      (sama polku kuin Tosite::lataa(int) -> lataaData). Raaka-alkuperäinen säilyy
 *      varmuuskopiota, eroja ja säilyvyystarkistusta varten. uusi() luo uuden tositteen.
 *   2. Muutokset tehdään VAIN näillä metodeilla (asetaPvm, asetaOtsikko, asetaViennit).
 *      asetaViennit korvaa vientilistan mallin resetillä: TositeViennit::asetaVienti/
 *      removeRows-polkuja EI käytetä, koska ne ajavat käyttöliittymän automaattisen
 *      ALV-rivien generoinnin (paivitaAalv) ja poistavat ALV-rivejä huomaamatta.
 *   3. esteet() / varoitukset() / vientiErot() ennen vahvistusta.
 *   4. tallenna() säilyttää alkuperäisen tilan (Tosite::tallenna(alkuperäinen tila)).
 *
 * Kaikki Tosite::tallenna():n sisäiset QMessageBox-kyselyt (ALV ALV-vapaassa kirjanpidossa,
 * erä tilillä ilman tase-erittelyä, asiakas-/huoneistoerä muulla kuin myyntisaatavatilillä,
 * debet ≠ kredit) tarkastetaan esteet():ssä etukäteen, joten tallennus ei koskaan
 * pysähdy modaaliseen ikkunaan.
 *
 * Tosite-olio luodaan new Tosite(nullptr) ja tuhotaan deleteLater():lla, kun
 * TositeMuokkaus tuhoutuu (shared_ptr).
 */
class TositeMuokkaus
{
public:
    using Ptr = std::shared_ptr<TositeMuokkaus>;
    using Latausvalmis = std::function<void(Ptr muokkaus, const QString& virhe)>;
    using MontaLadattu = std::function<void(QList<Ptr> muokkaukset, const QString& virhe)>;

    struct Tallennettu {
        int id = 0;
        int tunniste = 0;
        QDate pvm;
        QString sarja;
        int tila = 0;
    };
    /** virhe tyhjä = onnistui */
    using Tallennusvalmis = std::function<void(const Tallennettu& tulos, const QString& virhe)>;

    /** Yksi viennin ero alkuperäisen ja tallennettavan välillä */
    struct VientiEro {
        enum Laji { Ennallaan, Lisataan, Poistetaan, Muutetaan };
        Laji laji = Ennallaan;
        int vientiId = 0;
        TositeVienti ennen;
        TositeVienti jalkeen;
        QStringList kentat;          ///< muuttuneet näytettävät kentät (pvm, tili, debet, …)
        QStringList odottamattomat;  ///< muuttuneet muut kentät (estävät tallennuksen)
    };

    /** Erätarkistuksen syöte: yksi muuttuva/uusi/poistuva vienti */
    struct EraMuutos {
        int vientiId = 0;      ///< 0 = uusi vienti
        int vanhaTili = 0;
        int vanhaEra = 0;      ///< alkuperäinen erä (0 = ei erää)
        int uusiTili = 0;
        int uusiEra = 0;       ///< -1 = uusi erä, vientiId = oma erä, >0 = olemassa oleva erä
        bool poistetaan = false;
    };

    ~TositeMuokkaus();
    TositeMuokkaus(const TositeMuokkaus&) = delete;
    TositeMuokkaus& operator=(const TositeMuokkaus&) = delete;

    // ---- luonti -------------------------------------------------------------

    /** Lataa tositteen (GET /tositteet/{id}); valmis kutsutaan tasan kerran */
    static void lataa(int tositeId, Latausvalmis valmis);
    /** Lataa useita tositteita rinnakkain; ensimmäinen virhe keskeyttää */
    static void lataaMonta(const QList<int>& tositeIdt, MontaLadattu valmis);
    /** Uusi tosite (tila tallennettaessa KIRJANPIDOSSA, sarja tyypin mukaan) */
    static Ptr uusi(int tyyppi, const QDate& pvm, const QString& otsikko);

    // ---- tiedot -------------------------------------------------------------

    bool onkoUusi() const { return uusi_; }
    int id() const;
    int tyyppi() const;
    QDate pvm() const;
    QString otsikko() const;
    int alkuperainenTila() const { return alkuperainenTila_; }
    QDate alkuperainenPvm() const { return alkuperainenPvm_; }
    /** Raaka GET-vastaus sellaisenaan (tyhjä uudelle tositteelle) */
    const QVariantMap& alkuperainen() const { return alkuperainen_; }
    QList<TositeVienti> alkuperaisetViennit() const;
    /** Nykyinen työkopio vienneistä (mallin sisältö) */
    QList<TositeVienti> viennit() const;
    /** Tositetunnus, esim. "A 12/2025" (alkuperäinen) */
    QString tunnus() const;
    bool onkoLasku() const;
    Tosite* tosite() const { return tosite_; }

    // ---- muutokset ----------------------------------------------------------

    /** Muuttaa tositteen päivän; siirraViennit = myös viennit, joilla oli vanha päivä */
    void asetaPvm(const QDate& pvm, bool siirraViennit = true);
    void asetaOtsikko(const QString& otsikko);
    /** Korvaa vientilistan (mallin reset, ei ALV-automatiikkaa). Täyttää tyhjät selitteet otsikolla. */
    void asetaViennit(const QList<TositeVienti>& viennit);

    // ---- tarkastus ----------------------------------------------------------

    /** Täsmälleen Tosite::tallenna():n lähettämä data (ilman tilan asetusta) */
    QVariantMap tallennettava() const;
    /** Tallennuksen estävät virheet (tyhjä = saa tallentaa) */
    QStringList esteet() const;
    /** Ei-estävät huomiot vahvistusikkunaan */
    QStringList varoitukset() const;
    QList<VientiEro> vientiErot() const;
    bool onkoMuutoksia() const;
    qlonglong debetSnt() const;
    qlonglong kreditSnt() const;

    /** Erot JSON-muodossa (kuivaharjoituksen vastaukseen) */
    QJsonArray erotJson() const;
    /** Lisää muutosrivit vahvistukseen (asettaa sarakkeet, jos tyhjät) */
    void lisaaVahvistukseen(McpVahvistus& vahvistus) const;

    /** Onko sama kirjanpito auki kuin ladattaessa, eikä tietokanta ole vaihtunut välillä */
    bool samaKirjanpito() const;

    // ---- tallennus ----------------------------------------------------------

    /**
     * Tallentaa Tosite::tallenna(tila):lla. Tila = alkuperäinen tila (uudella KIRJANPIDOSSA).
     * Tarkistaa esteet ja samaKirjanpito() synkronisesti juuri ennen lähetystä.
     * Aikaraja: tila "epävarma", jos vastausta ei tule.
     */
    void tallenna(Tallennusvalmis valmis, int aikarajaMs = 45000);

    // ---- staattiset apurit ----------------------------------------------------

    /** Vertaa tuoreeltaan luettua tositetta ladattuun (erätietojen laskennalliset kentät ohitetaan) */
    static bool samaSisalto(const QVariantMap& a, const QVariantMap& b);

    /**
     * Vertaa tallennuksen jälkeen luettua tositetta odotettuun (tallennettava()).
     * Palauttaa poikkeamat (tyhjä = täsmää).
     */
    static QStringList vertaaTallennettuun(const QVariantMap& odotettu, int odotettuTila,
                                           const QVariantMap& luettu, int alkuperaisiaLiitteita);

    /**
     * Varmuuskopio JSON-tiedostoon:
     * AppDataLocation/mcp-varmuuskopiot/<kirjanpito>/<aikaleima>-<tyokalu>.json (QSaveFile)
     */
    static bool kirjoitaVarmuuskopio(const QString& tyokalu, const QJsonObject& sisalto,
                                     QString& polku, QString& virhe);
    /** Varmuuskopion tositeosa: {id, tunnus, alkuperainen, tallennettava} */
    QJsonObject varmuuskopioJson() const;

    /**
     * Erätarkistus (async):
     *  - kohde-erä (>0, ei oma) on olemassa, avaa erän ja on samalla tilillä kuin vienti
     *  - erän avaavaa vientiä ei poisteta / siirretä toiselle tilille tai erään, jos erään
     *    kuuluu muita vientejä, joita ei käsitellä samassa operaatiossa (kasiteltavat)
     * valmis(esteet, virhe): virhe = kyselyvirhe, esteet = sääntörikkeet.
     */
    static void tarkistaErat(const QList<EraMuutos>& muutokset, const QSet<int>& kasiteltavat,
                             std::function<void(const QStringList& esteet, const QString& virhe)> valmis);

    /**
     * Hakee vientien sijainnit (GET /tositteet?vienti=ID). Tulos: vientiId -> {"vienti": map,
     * "tosite_id", "tosite_tila", "tosite_pvm", "tunnus"}. Puuttuva vienti -> virhe.
     */
    static void haeViennit(const QList<int>& vientiIdt,
                           std::function<void(const QMap<int, QVariantMap>& tulos, const QString& virhe)> valmis);

    /** Viennin tiedot JSON:ksi (euroina) */
    static QJsonObject vientiJson(const TositeVienti& vienti);
    /** Euromerkkijonon tai luvun sentit */
    static qlonglong sentit(const QVariant& arvo);

    // ---- laajennukset: uuden tositteen tila, liitteet, tiliotteet ---------------

    /** Lisättävän liitteen tiedot (vahvistusikkunaa ja vastausta varten) */
    struct LiiteTieto {
        QString nimi;          ///< tiedoston nimi (näkyy Kitsaksessa)
        QString polku;         ///< alkuperäinen paikallinen polku
        QString tyyppi;        ///< MIME (KpKysely::tiedostotyyppi)
        qint64 koko = 0;       ///< alkuperäisen tiedoston koko tavuina
        QString tiiviste;      ///< SHA-256 (heksa, 16 ensimmäistä merkkiä)
    };

    /** Kitsaksen liitteen enimmäiskoko (LiitteetModel::esikasittely näyttää yli menevästä ikkunan) */
    static constexpr qint64 LIITE_MAKSIMI = 10 * 1024 * 1024;

    /**
     * Lukee paikallisen liitetiedoston ja tarkistaa sen etukäteen niin, ettei
     * Kitsaksen LiitteetModel::lisaa / esikasittely koskaan näytä ikkunaa:
     * absoluuttinen polku, tavallinen luettava tiedosto, koko <= LIITE_MAKSIMI,
     * tunnettu tiedostotyyppi (ei application/octet-stream), ei suurta HTML:ää.
     */
    static bool lueLiitetiedosto(const QString& polku, QByteArray& sisalto, LiiteTieto& tieto, QString& virhe);

    /**
     * Lisää liitteen tositteelle Kitsaksen omalla liitemekanismilla
     * (LiitteetModel::lisaa -> Liite TALLENNETTAVA; Tosite::tallenna lähettää sen
     * POST /liitteet/{tositeId} tositteen tallennuksen jälkeen, sama polku kuin käyttöliittymässä).
     */
    bool lisaaLiite(const QByteArray& sisalto, const LiiteTieto& tieto, QString& virhe);
    /** Tällä kierroksella lisätyt (vielä tallentamattomat) liitteet */
    QList<LiiteTieto> lisattavatLiitteet() const { return liitteet_; }

    /** Uuden tositteen tallennustila (oletus KIRJANPIDOSSA; esim. Tosite::LUONNOS). Ei vaikuta ladattuun. */
    void asetaUudenTila(int tila);

    /**
     * Sallii viennin kentän muuttumisen, vaikka se ei kuulu näytettäviin kenttiin
     * (esim. "tyyppi" tiliotteen pankkiviennillä). Muutos näytetään eroissa.
     */
    void salliKentanMuutos(const QString& kentta);
    /**
     * Tositetyypeillä, joilla Tosite::tallennettava johtaa tositteen kumppanin vienneistä
     * (tyyppi < MENO tai >= SIIRTO, esim. tiliote), kumppanin muutos on varoitus eikä este.
     */
    void salliJohdettuKumppani(bool sallitaan = true) { johdettuKumppani_ = sallitaan; }
    /**
     * Luonnostositteella (alkuperäinen tila < KIRJANPIDOSSA) muuttumattomat viennit, joilla
     * ei ole tiliä (keskeneräinen tiliote), eivät estä tallennusta.
     */
    void salliKeskeneraisetEnnallaan(bool sallitaan = true) { keskeneraisetEnnallaan_ = sallitaan; }
    /**
     * Sallii kentän muutoksen myös viennillä, jonka ALV-ilmoitus on jo annettu (ALV-koodillinen
     * vienti ilmoitetulla kaudella). Vain kentille, jotka eivät vaikuta ALV:iin, esim. "kohdennus"
     * ja "merkkaukset". Oletuksena tällaisia ovat vain "era" ja "selite".
     */
    void salliAlvNeutraaliMuutos(const QString& kentta) { alvNeutraalitLisa_.insert(kentta); }

private:
    TositeMuokkaus();
    void taytaSelitteet();
    void sailyvyys(QStringList& esteet, QStringList& varoitukset) const;
    void muistaKirjanpito();

    Tosite* tosite_ = nullptr;
    QVariantMap alkuperainen_;
    int alkuperainenTila_ = 0;
    QDate alkuperainenPvm_;
    bool uusi_ = false;
    bool pvmMuutettu_ = false;
    bool otsikkoMuutettu_ = false;
    QSet<int> poistettavat_;     ///< alkuperäiset viennit, jotka asetaViennit() jätti pois tarkoituksella
    QSet<QString> sallitutKentat_;   ///< salliKentanMuutos()
    bool johdettuKumppani_ = false;
    bool keskeneraisetEnnallaan_ = false;
    QSet<QString> alvNeutraalitLisa_;   ///< salliAlvNeutraaliMuutos()
    QList<LiiteTieto> liitteet_;

    QString kirjanpito_;
    YhteysModel* yhteys_ = nullptr;
    bool pilvi_ = false;
    std::shared_ptr<bool> vaihtui_;
};

#endif // TOSITEMUOKKAUS_H
