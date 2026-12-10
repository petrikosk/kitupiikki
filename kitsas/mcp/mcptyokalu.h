/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef MCPTYOKALU_H
#define MCPTYOKALU_H

#include <QJsonObject>
#include <QJsonValue>
#include <QJsonArray>
#include <QString>
#include <QList>
#include <functional>

/**
 * @brief Työkalun suorituksen tulos.
 *
 * Onnistuessa data sisältää JSON-tuloksen, epäonnistuessa virhe on ei-tyhjä.
 * Virhe palautetaan MCP-asiakkaalle tools/call-vastauksena, jossa isError = true,
 * jolloin kielimalli näkee virheen ja voi korjata parametrejaan.
 */
struct McpTulos
{
    QJsonValue data;
    QString virhe;
    /** Valinnaiset MCP-sisältölohkot, jotka lisätään JSON-tekstin perään,
     *  esim. {"type":"image","data":<base64>,"mimeType":"image/png"} */
    QJsonArray lisasisalto;

    static McpTulos ok(const QJsonValue& data) { McpTulos t; t.data = data; return t; }
    static McpTulos epaonnistui(const QString& virhe) { McpTulos t; t.virhe = virhe; return t; }
    bool onnistui() const { return virhe.isEmpty(); }
};

using McpValmis = std::function<void(const McpTulos&)>;

/**
 * @brief MCP-työkalun rajapinta.
 *
 * Työkalu suoritetaan pääsäikeessä. suorita() saa käynnistää asynkronisia
 * KpKysely-kutsuja (ks. McpKutsu) ja kutsuu valmis-funktiota TASAN KERRAN,
 * kun tulos on selvillä. Palvelin hoitaa aikakatkaisun ja kirjanpidon vaihdon.
 */
class McpTyokalu
{
public:
    virtual ~McpTyokalu() = default;

    /** Työkalun nimi MCP:ssä, esim. "tilit" */
    virtual QString nimi() const = 0;
    /** Kuvaus kielimallille (suomeksi): mitä palauttaa ja milloin käyttää */
    virtual QString kuvaus() const = 0;
    /** JSON Schema parametreille ({"type":"object","properties":{...}}) */
    virtual QJsonObject syoteSkeema() const = 0;
    /** Vaadittu käyttöoikeus (YhteysModel::Oikeus), 0 = ei vaatimusta */
    virtual qlonglong oikeus() const { return 0; }
    /** Muuttaako työkalu kirjanpitoa (näkyy vain, jos kirjoitus on sallittu asetuksista) */
    virtual bool kirjoittaa() const { return false; }

    virtual void suorita(const QJsonObject& parametrit, McpValmis valmis) = 0;
};

/** Apufunktio: JSON-skeema raakamerkkijonosta (R"(...)"). */
QJsonObject mcpSkeema(const char* json);

/** Rekisteröintifunktiot työkaluryhmille (toteutukset tyokalut/-hakemistossa) */
void rekisteroiKirjanpitoTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiSaldoTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiTositeTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiBudjettiTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiEraTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiTarkastusTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiKorjausTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiLiiteTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiTilioteTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiLisaysTyokalut(QList<McpTyokalu*>& lista);
void rekisteroiProjektiTyokalut(QList<McpTyokalu*>& lista);

#endif // MCPTYOKALU_H
