/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef MCPKUTSU_H
#define MCPKUTSU_H

#include <QObject>
#include <QVariant>
#include <QList>
#include <QPair>
#include <functional>

#include "db/kpkysely.h"

/**
 * @brief Asynkroninen reittikutsu auki olevaan kirjanpitoon (pilvi tai SQLite).
 *
 * Käärii kpk()-kyselyn niin, että takaisinkutsuista kutsutaan tasan yksi:
 * ok vastauksella tai virhe selityksellä (myös aikakatkaisu ja puuttuva yhteys).
 *
 * Esimerkki:
 *   McpKutsu::hae("/saldot", {{"pvm","2026-12-31"},{"tuloslaskelma",""}},
 *       [valmis](const QVariant& v){ ... },
 *       [valmis](const QString& e){ valmis(McpTulos::epaonnistui(e)); });
 *
 * Attribuutti, jonka arvo on tyhjä, lisätään pelkkänä avaimena (?tuloslaskelma).
 */
class McpKutsu : public QObject
{
    Q_OBJECT
public:
    using Attribuutit = QList<QPair<QString,QString>>;
    using Ok = std::function<void(const QVariant&)>;
    using Virhe = std::function<void(const QString&)>;

    static void hae(const QString& polku, const Attribuutit& attribuutit,
                    Ok ok, Virhe virhe);

    static void laheta(const QString& polku, KpKysely::Metodi metodi,
                       const QVariant& data, Ok ok, Virhe virhe,
                       const Attribuutit& attribuutit = Attribuutit());

    /** Aikakatkaisu millisekunteina */
    static constexpr int AIKAKATKAISU = 30000;

private:
    McpKutsu(Ok ok, Virhe virhe);
    void valmis(const QVariant* vastaus, const QString& virhe);

    Ok ok_;
    Virhe virhe_;
    bool valmis_ = false;
};

/**
 * @brief Kokoaa useamman rinnakkaisen McpKutsun tuloksen.
 *
 * Luo Kokoaja, kutsu lisaa() jokaista kyselyä varten ja käynnistä kyselyt
 * palautetuilla funktioilla. Kun kaikki ovat valmiita, kutsutaan valmis(tulokset)
 * tai ensimmäisen virheen kohdalla virhe(). Kokoaja tuhoaa itsensä.
 */
class McpKokoaja : public QObject
{
    Q_OBJECT
public:
    McpKokoaja(int maara,
               std::function<void(const QList<QVariant>&)> valmis,
               McpKutsu::Virhe virhe);

    McpKutsu::Ok okIndeksille(int indeksi);
    McpKutsu::Virhe virheFunktio();

private:
    void tarkasta();

    QList<QVariant> tulokset_;
    int jaljella_;
    bool paattynyt_ = false;
    std::function<void(const QList<QVariant>&)> valmis_;
    McpKutsu::Virhe virhe_;
};

#endif // MCPKUTSU_H
