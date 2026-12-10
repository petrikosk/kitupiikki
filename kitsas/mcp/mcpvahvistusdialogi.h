/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef MCPVAHVISTUSDIALOGI_H
#define MCPVAHVISTUSDIALOGI_H

#include <QDialog>
#include <QString>
#include <QStringList>
#include <QList>
#include <QPair>
#include <functional>

#include "mcp/budjettimuutos.h"

class QLabel;
class QTimer;
class QPushButton;

/**
 * @brief Yleinen kuvaus vahvistettavasta muutoksesta.
 *
 * Jokainen MCP:n kautta tehtävä kirjanpidon muutos näytetään käyttäjälle
 * tällä rakenteella ennen tallennusta.
 */
struct McpVahvistus
{
    enum RivinTyyli { Normaali, Lisataan, Poistetaan, Muutetaan };

    QString ikkunanOtsikko;          ///< esim. "Vahvista tositteen korjaus (MCP)"
    QString johdanto;                ///< HTML: mitä avustaja pyytää tekemään
    QList<QPair<QString,QString>> tiedot;   ///< avain–arvo-rivit (esim. Kirjanpito, Tosite)
    QStringList sarakkeet;           ///< muutostaulukon sarakkeet
    QList<int> oikealleSarakkeet;    ///< numerosarakkeiden indeksit
    QList<QStringList> rivit;        ///< taulukon rivit
    QList<RivinTyyli> tyylit;        ///< rivien korostus (sama pituus kuin rivit, tai tyhjä)
    QString lisatieto;               ///< HTML taulukon alle (esim. summat)
    QStringList varoitukset;         ///< näytetään keltaisella
    QString hyvaksyNappi;            ///< esim. "Tallenna korjaus"
};

/**
 * @brief Vahvistusdialogi MCP:n kautta pyydetyille muutoksille.
 *
 * Dialogi on EI-BLOKKAAVA: kysy() palaa heti, ja vastaus-funktiota kutsutaan
 * tasan kerran, kun käyttäjä hyväksyy (true) tai hylkää (false). Hylkäykseksi
 * tulkitaan myös ikkunan sulkeminen, aikarajan umpeutuminen ja avoimen
 * kirjanpidon vaihtuminen. Dialogi tuhoaa itsensä suljettaessa.
 *
 * Kaikki MCP:n kirjoittavat työkalut KUTSUVAT TÄTÄ ennen muutosta; vahvistusta
 * ei voi ohittaa asetuksista.
 */
class McpVahvistusDialogi : public QDialog
{
    Q_OBJECT
public:
    /** MCP-palvelimen työkaluaikakatkaisu on 120 s; dialogi sulkeutuu ennen sitä */
    static constexpr int OLETUS_AIKARAJA_S = 90;

    static void kysy(const McpVahvistus& vahvistus,
                     std::function<void(bool hyvaksytty)> vastaus,
                     int aikarajaSekuntia = OLETUS_AIKARAJA_S);

    static void kysyBudjetti(const QString& kirjanpito,
                             const QString& tilikausi,
                             BudjettiMuutos::Tila tila,
                             const BudjettiMuutos& muutos,
                             std::function<void(bool hyvaksytty)> vastaus,
                             int aikarajaSekuntia = OLETUS_AIKARAJA_S);

    /** Apufunktio: sentit muotoon "1 234,56 €" */
    static QString euroa(qlonglong sentit);

    /**
     * @brief Odottaako jokin vahvistus vielä käyttäjää (tai tallennus juuri hyväksyttyä muutosta)?
     *
     * Tosi, kun vahvistusdialogi on auki tai edellinen suljettiin alle
     * @p jalkiaikaSekuntia sitten. MCP-palvelin ei katkaise työkalua
     * aikakatkaisulla niin kauan kuin tämä on tosi, jotta käyttäjä voi
     * pysäyttää dialogin aikarajan ja lukea muutokset rauhassa.
     */
    static bool odottaaKayttajaa(int jalkiaikaSekuntia = 60);

    ~McpVahvistusDialogi() override;

private:
    McpVahvistusDialogi(QWidget* parent, const McpVahvistus& vahvistus, int aikarajaSekuntia);

    void paivitaLaskuri();
    void pysaytaAikaraja();

    QLabel* laskuriLabel_ = nullptr;
    QTimer* laskuri_ = nullptr;
    QPushButton* pysaytaNappi_ = nullptr;
    int jaljella_ = 0;
    bool pysaytetty_ = false;
};

#endif // MCPVAHVISTUSDIALOGI_H
