/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef MCPAPU_H
#define MCPAPU_H

#include <QJsonObject>
#include <QJsonArray>
#include <QDate>
#include <QString>
#include <QVariant>
#include <climits>

#include "db/tilikausi.h"

/**
 * Yhteiset apufunktiot MCP-työkaluille.
 */
namespace McpApu
{
    /** Pyöristää euromäärän kahteen desimaaliin JSON-tulosteeseen */
    double euro(double arvo);
    /** Sentit euroiksi (kaksi desimaalia) */
    double sentitEuroiksi(qlonglong sentit);
    /** Euromäärä (double tai merkkijono "12.34") sentteinä */
    qlonglong sentteina(const QVariant& euroa);

    /** ISO-päivämäärä parametrista; tyhjä/virheellinen -> QDate() */
    QDate pvm(const QJsonObject& parametrit, const QString& avain);

    /**
     * Tulkitsee tilikausiparametrin: tilikauden alkupäivä tai mikä tahansa
     * kauden päivä. Tyhjä parametri = nykyinen tilikausi (kp()->paivamaara()).
     * Palauttaa false ja asettaa virheen, jos kautta ei löydy.
     */
    bool tilikausi(const QJsonObject& parametrit, const QString& avain, Tilikausi& kausi, QString& virhe);

    /** Tilikausi JSON-oliona: alkaa, loppuu, tunnus, lukittu */
    QJsonObject tilikausiJson(const Tilikausi& kausi);

    /** Onko tilikausi lukittu (alkaa ennen tai samana päivänä kuin TilitPaatetty) */
    bool lukittu(const Tilikausi& kausi);

    /** Kokonaisluku parametrista oletusarvolla ja ylärajalla */
    int luku(const QJsonObject& parametrit, const QString& avain, int oletus, int maksimi = INT_MAX);

    /**
     * Sivuttaa listan: palauttaa {"rivit":[...], "yhteensa":n, "siirtyma":s, "raja":r, "lisaa":bool}
     */
    QJsonObject sivuta(const QJsonArray& kaikki, int siirtyma, int raja);

    /** Tilin nimi auki olevan kirjanpidon tilikartasta (tyhjä, jos tiliä ei ole) */
    QString tilinNimi(int numero);

    /** Kohdennuksen nimi (0 = Yleinen) */
    QString kohdennuksenNimi(int id);
}

#endif // MCPAPU_H
