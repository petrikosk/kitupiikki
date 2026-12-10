/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "mcpasetukset.h"

#include "db/kirjanpito.h"

#include <QSettings>
#include <QRandomGenerator>

namespace {
QSettings* s() { return kp()->settings(); }
}

namespace McpAsetukset {

bool kaytossa() { return s()->value("MCP/Kaytossa", false).toBool(); }
void asetaKaytossa(bool kaytossa) { s()->setValue("MCP/Kaytossa", kaytossa); }

int portti() { return s()->value("MCP/Portti", OLETUSPORTTI).toInt(); }
void asetaPortti(int portti) { s()->setValue("MCP/Portti", portti); }

QString token()
{
    QString t = s()->value("MCP/Token").toString();
    if( t.isEmpty())
        t = uusiToken();
    return t;
}

QString uusiToken()
{
    // 32 satunnaista tavua heksana (256 bittiä)
    QByteArray tavut;
    tavut.resize(32);
    QRandomGenerator* rng = QRandomGenerator::system();
    for(int i=0; i < tavut.size(); i++)
        tavut[i] = static_cast<char>(rng->bounded(256));
    const QString t = QString::fromLatin1(tavut.toHex());
    s()->setValue("MCP/Token", t);
    return t;
}

// Oletuksena päällä: jokainen muutos hyväksytään joka tapauksessa vahvistusikkunassa.
bool salliKirjoitus() { return s()->value("MCP/SalliKirjoitus", true).toBool(); }
void asetaSalliKirjoitus(bool salli) { s()->setValue("MCP/SalliKirjoitus", salli); }

// Vahvistus on pakollinen kaikille MCP:n kautta tehtäville muutoksille; asetusta ei voi ohittaa
bool vaadiVahvistus() { return true; }
void asetaVaadiVahvistus(bool vaadi) { s()->setValue("MCP/VaadiVahvistus", vaadi); }

}
