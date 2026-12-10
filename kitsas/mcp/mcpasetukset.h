/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef MCPASETUKSET_H
#define MCPASETUKSET_H

#include <QString>

/**
 * @brief MCP-asetukset tallennetaan koneelle (kp()->settings(), ryhmä "MCP"),
 * eivät kirjanpitoon. Token ei siis siirry pilveen.
 */
namespace McpAsetukset
{
    bool kaytossa();
    void asetaKaytossa(bool kaytossa);

    int portti();
    void asetaPortti(int portti);

    /** Palauttaa tokenin; luo uuden satunnaisen, jos ei ole vielä olemassa */
    QString token();
    QString uusiToken();

    bool salliKirjoitus();
    void asetaSalliKirjoitus(bool salli);

    bool vaadiVahvistus();
    void asetaVaadiVahvistus(bool vaadi);

    constexpr int OLETUSPORTTI = 7387;
}

#endif // MCPASETUKSET_H
