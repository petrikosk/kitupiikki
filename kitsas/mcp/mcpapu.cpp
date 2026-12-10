/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "mcpapu.h"

#include "db/kirjanpito.h"
#include "db/tilikausimodel.h"
#include "db/tilimodel.h"
#include "db/kohdennusmodel.h"

#include <QtMath>
#include <climits>

namespace McpApu {

double euro(double arvo)
{
    return qRound64(arvo * 100.0) / 100.0;
}

double sentitEuroiksi(qlonglong sentit)
{
    return sentit / 100.0;
}

qlonglong sentteina(const QVariant &euroa)
{
    if( euroa.typeId() == QMetaType::QString) {
        QString s = euroa.toString().trimmed();
        s.replace(',', '.').remove(' ');
        return qRound64(s.toDouble() * 100.0);
    }
    return qRound64(euroa.toDouble() * 100.0);
}

QDate pvm(const QJsonObject &parametrit, const QString &avain)
{
    return QDate::fromString(parametrit.value(avain).toString(), Qt::ISODate);
}

bool tilikausi(const QJsonObject &parametrit, const QString &avain, Tilikausi &kausi, QString &virhe)
{
    const QString arvo = parametrit.value(avain).toString().trimmed();
    QDate paiva = arvo.isEmpty() ? kp()->paivamaara() : QDate::fromString(arvo, Qt::ISODate);
    if( !paiva.isValid() && arvo.length() == 4) {
        // Pelkkä vuosi: kausi, joka päättyy kyseisenä vuonna
        const int vuosi = arvo.toInt();
        TilikausiModel* kaudet = kp()->tilikaudet();
        for(int i=0; i < kaudet->rowCount(); i++) {
            const Tilikausi k = kaudet->tilikausiIndeksilla(i);
            if( k.paattyy().year() == vuosi) {
                kausi = k;
                return true;
            }
        }
    }
    if( !paiva.isValid()) {
        virhe = QObject::tr("Virheellinen tilikausi '%1'. Anna tilikauden alkupäivä muodossa VVVV-KK-PP.").arg(arvo);
        return false;
    }
    kausi = kp()->tilikaudet()->tilikausiPaivalle(paiva);
    if( !kausi.alkaa().isValid()) {
        virhe = QObject::tr("Päivälle %1 ei ole tilikautta. Tilikaudet saat työkalulla tilikaudet.")
                    .arg(paiva.toString(Qt::ISODate));
        return false;
    }
    return true;
}

bool lukittu(const Tilikausi &kausi)
{
    const QDate paatetty = kp()->tilitpaatetty();
    return paatetty.isValid() && kausi.alkaa() <= paatetty;
}

QJsonObject tilikausiJson(const Tilikausi &kausi)
{
    return QJsonObject{
        {"alkaa", kausi.alkaa().toString(Qt::ISODate)},
        {"loppuu", kausi.paattyy().toString(Qt::ISODate)},
        {"tunnus", kausi.kausitunnus()},
        {"lukittu", lukittu(kausi)}
    };
}

int luku(const QJsonObject &parametrit, const QString &avain, int oletus, int maksimi)
{
    if( !parametrit.contains(avain))
        return oletus;
    const int arvo = parametrit.value(avain).toInt(oletus);
    return qBound(0, arvo, maksimi);
}

QJsonObject sivuta(const QJsonArray &kaikki, int siirtyma, int raja)
{
    QJsonArray rivit;
    const int loppu = qMin(static_cast<int>(kaikki.size()), siirtyma + raja);
    for(int i = siirtyma; i < loppu; i++)
        rivit.append(kaikki.at(i));
    return QJsonObject{
        {"rivit", rivit},
        {"yhteensa", kaikki.size()},
        {"siirtyma", siirtyma},
        {"raja", raja},
        {"lisaa", loppu < kaikki.size()}
    };
}

QString tilinNimi(int numero)
{
    Tili* tili = kp()->tilit()->tili(numero);
    return tili ? tili->nimi() : QString();
}

QString kohdennuksenNimi(int id)
{
    return kp()->kohdennukset()->kohdennus(id).nimi();
}

}
