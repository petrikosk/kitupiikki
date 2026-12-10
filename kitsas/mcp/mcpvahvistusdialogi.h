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
#include <functional>

#include "mcp/budjettimuutos.h"

class QLabel;
class QTimer;

/**
 * @brief Vahvistusdialogi MCP:n kautta pyydetylle budjetin tallennukselle.
 *
 * Dialogi on EI-BLOKKAAVA: kysy() palaa heti, ja vastaus-funktiota kutsutaan
 * tasan kerran, kun käyttäjä hyväksyy (true) tai hylkää (false). Hylkäykseksi
 * tulkitaan myös ikkunan sulkeminen, aikarajan umpeutuminen ja avoimen
 * kirjanpidon vaihtuminen. Dialogi tuhoaa itsensä suljettaessa.
 */
class McpVahvistusDialogi : public QDialog
{
    Q_OBJECT
public:
    /** MCP-palvelimen työkaluaikakatkaisu on 120 s; dialogi sulkeutuu ennen sitä */
    static constexpr int OLETUS_AIKARAJA_S = 90;

    static void kysyBudjetti(const QString& kirjanpito,
                             const QString& tilikausi,
                             BudjettiMuutos::Tila tila,
                             const BudjettiMuutos& muutos,
                             std::function<void(bool hyvaksytty)> vastaus,
                             int aikarajaSekuntia = OLETUS_AIKARAJA_S);

private:
    McpVahvistusDialogi(QWidget* parent,
                        const QString& kirjanpito,
                        const QString& tilikausi,
                        BudjettiMuutos::Tila tila,
                        const BudjettiMuutos& muutos,
                        int aikarajaSekuntia);

    void paivitaLaskuri();

    QLabel* laskuriLabel_ = nullptr;
    QTimer* laskuri_ = nullptr;
    int jaljella_ = 0;
};

#endif // MCPVAHVISTUSDIALOGI_H
