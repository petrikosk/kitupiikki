/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "budjettimuutos.h"

#include "db/kirjanpito.h"
#include "db/tilimodel.h"
#include "db/kohdennusmodel.h"
#include "db/tilityyppimodel.h"

#include <QJsonArray>
#include <QObject>
#include <cmath>

namespace {

/** Suurin hyväksytty yksittäinen budjettisumma euroina */
constexpr double MAKSIMI_EUROA = 1.0e11;

QString euroTeksti(qlonglong sentit)
{
    return QString::number(sentit / 100.0, 'f', 2);
}

} // namespace

BudjettiMuutos::BudjettiMuutos(TiliHaku tilit, KohdennusHaku kohdennukset)
    : tilit_(tilit ? tilit : kirjanpidonTilit()),
      kohdennukset_(kohdennukset ? kohdennukset : kirjanpidonKohdennukset())
{
}

void BudjettiMuutos::asetaKausi(const QDate &alkaa, const QDate &paattyy)
{
    kausiAlkaa_ = alkaa;
    kausiPaattyy_ = paattyy;
}

bool BudjettiMuutos::laske(const QVariantMap &nykyinen, const QVariantList &rivit, Tila tila)
{
    virheet_.clear();
    varoitukset_.clear();
    muutokset_.clear();
    uusi_.clear();

    vanha_ = sentteina(nykyinen, &virheet_);

    if( rivit.isEmpty()) {
        virheet_.append(tila == Korvaa
            ? QObject::tr("Rivit puuttuvat. Tyhjä rivilista korvaa-tilassa poistaisi koko tilikauden budjetin, eikä sitä sallita.")
            : QObject::tr("Rivit puuttuvat: anna vähintään yksi rivi {tili, kohdennus, euro}."));
        return false;
    }

    Sentit annetut;

    for(int i = 0; i < rivit.size(); i++) {
        const QString riviTunnus = QObject::tr("Rivi %1").arg(i + 1);
        const QVariant& riviVariant = rivit.at(i);
        if( riviVariant.typeId() != QMetaType::QVariantMap) {
            virheet_.append(QObject::tr("%1: rivin pitää olla olio {tili, kohdennus, euro}.").arg(riviTunnus));
            continue;
        }
        const QVariantMap rivi = riviVariant.toMap();

        // Tili
        int tili = 0;
        if( !rivi.contains("tili") || !tulkitseKokonaisluku(rivi.value("tili"), tili) || tili <= 0) {
            virheet_.append(QObject::tr("%1: tilinumero puuttuu tai on virheellinen (%2).")
                                .arg(riviTunnus, rivi.value("tili").toString()));
            continue;
        }
        const QString tiliTunnus = QObject::tr("%1 (tili %2)").arg(riviTunnus).arg(tili);

        // Kohdennus (oletus 0 = Yleinen)
        int kohdennus = 0;
        const QVariant kohdennusArvo = rivi.value("kohdennus");
        if( kohdennusArvo.isValid() && !kohdennusArvo.isNull()) {
            if( !tulkitseKokonaisluku(kohdennusArvo, kohdennus) || kohdennus < 0) {
                virheet_.append(QObject::tr("%1: kohdennuksen id on virheellinen (%2).")
                                    .arg(tiliTunnus, kohdennusArvo.toString()));
                continue;
            }
        }

        // Summa
        qlonglong sentit = 0;
        if( !rivi.contains("euro") || !euroSenteiksi(rivi.value("euro"), sentit)) {
            virheet_.append(QObject::tr("%1: euro puuttuu tai ei ole kelvollinen luku (%2).")
                                .arg(tiliTunnus, rivi.value("euro").toString()));
            continue;
        }

        bool riviOk = true;

        const TiliTieto tiliTieto = tilit_(tili);
        if( !tiliTieto.loytyy) {
            virheet_.append(QObject::tr("%1: tiliä %2 ei ole kirjanpidon tilikartassa.").arg(tiliTunnus).arg(tili));
            riviOk = false;
        } else if( !tiliTieto.tulostili) {
            virheet_.append(QObject::tr("%1: tili %2 %3 ei ole tuloslaskelman tili. Budjetoida voi vain tulos- ja menotilejä.")
                                .arg(tiliTunnus).arg(tili).arg(tiliTieto.nimi));
            riviOk = false;
        } else {
            if( tiliTieto.piilotettu)
                varoitukset_.append(QObject::tr("%1: tili %2 %3 on piilotettu tilikartassa, joten se ei näy Kitsaksen budjetti-ikkunassa.")
                                        .arg(tiliTunnus).arg(tili).arg(tiliTieto.nimi));
            if( tiliTieto.tulo && sentit < 0)
                varoitukset_.append(QObject::tr("%1: tulotilin %2 %3 budjetti on negatiivinen (%4). Tulot budjetoidaan positiivisina.")
                                        .arg(tiliTunnus).arg(tili).arg(tiliTieto.nimi, euroTeksti(sentit)));
            if( tiliTieto.meno && sentit > 0)
                varoitukset_.append(QObject::tr("%1: menotilin %2 %3 budjetti on positiivinen (%4). Menot budjetoidaan negatiivisina, esim. -1000.")
                                        .arg(tiliTunnus).arg(tili).arg(tiliTieto.nimi, euroTeksti(sentit)));
        }

        const KohdennusTieto kohdennusTieto = kohdennukset_(kohdennus);
        if( !kohdennusTieto.loytyy) {
            virheet_.append(QObject::tr("%1: kohdennusta %2 ei ole. Kohdennukset saat työkalulla kohdennukset (0 = Yleinen).")
                                .arg(tiliTunnus).arg(kohdennus));
            riviOk = false;
        } else if( kohdennusTieto.merkkaus) {
            virheet_.append(QObject::tr("%1: %2 on merkkaus. Budjetoida voi vain kustannuspaikoille ja projekteille.")
                                .arg(tiliTunnus, kohdennusTieto.nimi));
            riviOk = false;
        } else if( kausiAlkaa_.isValid() && kausiPaattyy_.isValid()) {
            if( (kohdennusTieto.alkaa.isValid() && kohdennusTieto.alkaa > kausiPaattyy_) ||
                (kohdennusTieto.paattyy.isValid() && kohdennusTieto.paattyy < kausiAlkaa_))
                varoitukset_.append(QObject::tr("%1: kohdennus %2 ei ole voimassa tilikaudella, joten se ei näy Kitsaksen budjetti-ikkunassa.")
                                        .arg(tiliTunnus, kohdennusTieto.nimi));
        }

        const Avain avain(kohdennus, tili);
        if( annetut.contains(avain)) {
            virheet_.append(QObject::tr("%1: sama tili %2 ja kohdennus %3 on annettu useammin kuin kerran.")
                                .arg(tiliTunnus).arg(tili).arg(kohdennus));
            riviOk = false;
        }

        if( riviOk )
            annetut.insert(avain, sentit);
    }

    if( !virheet_.isEmpty())
        return false;

    // Uusi budjetti
    if( tila == Yhdista)
        uusi_ = vanha_;
    QMapIterator<Avain, qlonglong> iter(annetut);
    while( iter.hasNext()) {
        iter.next();
        if( iter.value() == 0)
            uusi_.remove(iter.key());
        else
            uusi_.insert(iter.key(), iter.value());
    }

    // Muutoslista vanhan ja uuden avainten yhdisteestä
    Sentit kaikki = vanha_;
    for(auto it = uusi_.constBegin(); it != uusi_.constEnd(); ++it)
        kaikki.insert(it.key(), 0);

    for(auto it = kaikki.constBegin(); it != kaikki.constEnd(); ++it) {
        const qlonglong vanha = vanha_.value(it.key(), 0);
        const qlonglong uusi = uusi_.value(it.key(), 0);
        if( vanha == uusi)
            continue;
        Muutos muutos;
        muutos.kohdennus = it.key().first;
        muutos.tili = it.key().second;
        muutos.tilinNimi = tilit_(muutos.tili).nimi;
        muutos.kohdennuksenNimi = kohdennukset_(muutos.kohdennus).nimi;
        muutos.vanha = vanha;
        muutos.uusi = uusi;
        muutokset_.append(muutos);
    }

    return true;
}

BudjettiMuutos::Summat BudjettiMuutos::summat(const Sentit &budjetti) const
{
    Summat s;
    for(auto it = budjetti.constBegin(); it != budjetti.constEnd(); ++it) {
        const TiliTieto tieto = tilit_(it.key().second);
        if( tieto.tulo)
            s.tulot += it.value();
        else if( tieto.meno)
            s.menot += it.value();
        else
            s.muut += it.value();
    }
    return s;
}

QJsonObject BudjettiMuutos::json() const
{
    QJsonArray muutokset;
    for(const Muutos& m : muutokset_)
        muutokset.append(muutosJson(m));

    QJsonObject tulos{
        {"muutettuja_riveja", static_cast<int>(muutokset_.size())},
        {"muutokset", muutokset},
        {"summat", QJsonObject{
             {"ennen", summatJson(summatEnnen())},
             {"jalkeen", summatJson(summatJalkeen())}
         }}
    };
    if( !virheet_.isEmpty())
        tulos.insert("virheet", QJsonArray::fromStringList(virheet_));
    if( !varoitukset_.isEmpty())
        tulos.insert("varoitukset", QJsonArray::fromStringList(varoitukset_));
    return tulos;
}

QJsonObject BudjettiMuutos::muutosJson(const Muutos &muutos)
{
    return QJsonObject{
        {"tili", muutos.tili},
        {"nimi", muutos.tilinNimi},
        {"kohdennus", muutos.kohdennus},
        {"kohdennus_nimi", muutos.kohdennuksenNimi},
        {"vanha", euroina(muutos.vanha)},
        {"uusi", euroina(muutos.uusi)},
        {"erotus", euroina(muutos.erotus())}
    };
}

QJsonObject BudjettiMuutos::summatJson(const Summat &summat)
{
    QJsonObject o{
        {"tulot", euroina(summat.tulot)},
        {"menot", euroina(summat.menot)},
        {"tulos", euroina(summat.tulos())}
    };
    if( summat.muut)
        o.insert("muut", euroina(summat.muut));
    return o;
}

bool BudjettiMuutos::tulkitseTila(const QString &teksti, Tila &tila)
{
    const QString t = teksti.trimmed().toLower();
    if( t.isEmpty() || t == "yhdista" || t == QString::fromUtf8("yhdistä")) {
        tila = Yhdista;
        return true;
    }
    if( t == "korvaa") {
        tila = Korvaa;
        return true;
    }
    return false;
}

QString BudjettiMuutos::tilaTekstina(Tila tila)
{
    return tila == Korvaa ? QStringLiteral("korvaa") : QStringLiteral("yhdista");
}

BudjettiMuutos::Sentit BudjettiMuutos::sentteina(const QVariantMap &budjetti, QStringList *virheet)
{
    Sentit sentit;
    for(auto kit = budjetti.constBegin(); kit != budjetti.constEnd(); ++kit) {
        bool kohdennusOk = false;
        const int kohdennus = kit.key().toInt(&kohdennusOk);
        if( !kohdennusOk) {
            if( virheet)
                virheet->append(QObject::tr("Nykyisessä budjetissa on virheellinen kohdennus '%1'.").arg(kit.key()));
            continue;
        }
        const QVariantMap tilit = kit.value().toMap();
        for(auto tit = tilit.constBegin(); tit != tilit.constEnd(); ++tit) {
            bool tiliOk = false;
            const int tili = tit.key().toInt(&tiliOk);
            qlonglong snt = 0;
            if( !tiliOk || !euroSenteiksi(tit.value(), snt)) {
                if( virheet)
                    virheet->append(QObject::tr("Nykyisessä budjetissa on virheellinen rivi: kohdennus %1, tili '%2', arvo '%3'.")
                                        .arg(kit.key(), tit.key(), tit.value().toString()));
                continue;
            }
            if( snt != 0)
                sentit.insert(Avain(kohdennus, tili), snt);
        }
    }
    return sentit;
}

QVariantMap BudjettiMuutos::budjetiksi(const Sentit &sentit)
{
    QVariantMap budjetti;
    for(auto it = sentit.constBegin(); it != sentit.constEnd(); ++it) {
        if( it.value() == 0)
            continue;
        const QString kohdennus = QString::number(it.key().first);
        QVariantMap tilit = budjetti.value(kohdennus).toMap();
        tilit.insert(QString::number(it.key().second), euroina(it.value()));
        budjetti.insert(kohdennus, tilit);
    }
    return budjetti;
}

bool BudjettiMuutos::euroSenteiksi(const QVariant &arvo, qlonglong &sentit)
{
    double euroa = 0.0;
    switch (arvo.typeId()) {
    case QMetaType::Double:
    case QMetaType::Float:
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
    case QMetaType::Short:
    case QMetaType::UShort:
    case QMetaType::Long:
    case QMetaType::ULong:
        euroa = arvo.toDouble();
        break;
    case QMetaType::QString:
    case QMetaType::QByteArray:
    {
        QString s = arvo.toString().trimmed();
        s.remove(' ').remove(QChar(0x00A0)).remove(QChar(0x202F)).remove(QString::fromUtf8("€"));
        s.replace(',', '.').replace(QChar(0x2212), '-');
        if( s.isEmpty())
            return false;
        bool ok = false;
        euroa = s.toDouble(&ok);
        if( !ok)
            return false;
        break;
    }
    default:
        return false;
    }
    if( !std::isfinite(euroa) || std::fabs(euroa) > MAKSIMI_EUROA)
        return false;
    sentit = qRound64(euroa * 100.0);
    return true;
}

bool BudjettiMuutos::tulkitseKokonaisluku(const QVariant &arvo, int &luku)
{
    switch (arvo.typeId()) {
    case QMetaType::Double:
    case QMetaType::Float:
    {
        const double d = arvo.toDouble();
        if( !std::isfinite(d) || d != std::floor(d) || std::fabs(d) > 2.0e9)
            return false;
        luku = static_cast<int>(d);
        return true;
    }
    case QMetaType::Int:
    case QMetaType::UInt:
    case QMetaType::LongLong:
    case QMetaType::ULongLong:
    case QMetaType::Short:
    case QMetaType::UShort:
    case QMetaType::Long:
    case QMetaType::ULong:
    {
        bool ok = false;
        luku = arvo.toInt(&ok);
        return ok;
    }
    case QMetaType::QString:
    case QMetaType::QByteArray:
    {
        bool ok = false;
        luku = arvo.toString().trimmed().toInt(&ok);
        return ok;
    }
    default:
        return false;
    }
}

BudjettiMuutos::TiliHaku BudjettiMuutos::kirjanpidonTilit()
{
    return [](int numero) {
        TiliTieto tieto;
        Tili* tili = kp()->tilit() ? kp()->tilit()->tili(numero) : nullptr;
        if( !tili)
            return tieto;
        tieto.loytyy = true;
        tieto.tulostili = tili->onko(TiliLaji::TULOS);
        tieto.tulo = tili->onko(TiliLaji::TULO);
        tieto.meno = tili->onko(TiliLaji::MENO);
        tieto.piilotettu = tili->tila() == 0;
        tieto.nimi = tili->nimi();
        return tieto;
    };
}

BudjettiMuutos::KohdennusHaku BudjettiMuutos::kirjanpidonKohdennukset()
{
    return [](int id) {
        KohdennusTieto tieto;
        if( kp()->kohdennukset()) {
            const QList<Kohdennus> lista = kp()->kohdennukset()->kohdennukset();
            for(const Kohdennus& k : lista) {
                if( k.id() == id) {
                    tieto.loytyy = true;
                    tieto.merkkaus = k.tyyppi() == Kohdennus::MERKKAUS;
                    tieto.nimi = k.nimi();
                    tieto.alkaa = k.alkaa();
                    tieto.paattyy = k.paattyy();
                    break;
                }
            }
        }
        if( id == 0 && !tieto.loytyy) {
            // Yleinen kohdennus on aina olemassa
            tieto.loytyy = true;
            tieto.nimi = QObject::tr("Yleinen");
        }
        return tieto;
    };
}
