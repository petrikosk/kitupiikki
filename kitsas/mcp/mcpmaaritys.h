/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef MCPMAARITYS_H
#define MCPMAARITYS_H

#include "maaritys/maarityswidget.h"

class QCheckBox;
class QSpinBox;
class QLineEdit;
class QLabel;
class QPlainTextEdit;

/**
 * @brief Asetussivu "MCP-yhteys": palvelimen käyttöönotto, portti, token,
 * kirjoitusoikeus ja valmiit asetuspätkät Claude Codelle / Claude Desktopille.
 */
class McpMaaritys : public MaaritysWidget
{
    Q_OBJECT
public:
    McpMaaritys();

    bool nollaa() override;
    bool tallenna() override;
    bool onkoMuokattu() override;

private:
    void paivitaTila();
    void paivitaOhjeet();
    void uusiToken();
    void kopioi(const QString& teksti);

    QCheckBox* kaytossa_;
    QSpinBox* portti_;
    QLineEdit* token_;
    QCheckBox* salliKirjoitus_;
    QCheckBox* vaadiVahvistus_;
    QLabel* tila_;
    QPlainTextEdit* claudeCode_;
    QPlainTextEdit* claudeDesktop_;
};

#endif // MCPMAARITYS_H
