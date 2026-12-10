/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "mcpkutsu.h"
#include "mcptyokalu.h"

#include "db/kirjanpito.h"

#include <QTimer>
#include <QJsonDocument>
#include <QPointer>

QJsonObject mcpSkeema(const char *json)
{
    return QJsonDocument::fromJson(QByteArray(json)).object();
}

McpKutsu::McpKutsu(Ok ok, Virhe virhe)
    : QObject(kp()), ok_(ok), virhe_(virhe)
{
    QTimer::singleShot(AIKAKATKAISU, this, [this] {
        valmis(nullptr, tr("Aikakatkaisu: kirjanpito ei vastannut %1 sekunnissa").arg(AIKAKATKAISU / 1000));
    });
    // Kirjanpidon vaihtuessa kesken jääneet kyselyt perutaan
    connect(kp(), &Kirjanpito::tietokantaVaihtui, this, [this] {
        valmis(nullptr, tr("Kitsaksessa avattu kirjanpito vaihtui kesken kyselyn"));
    });
}

void McpKutsu::valmis(const QVariant *vastaus, const QString &virhe)
{
    if( valmis_ )
        return;
    valmis_ = true;
    if( virhe.isEmpty() && vastaus )
        ok_(*vastaus);
    else
        virhe_(virhe.isEmpty() ? tr("Tuntematon virhe") : virhe);
    deleteLater();
}

void McpKutsu::hae(const QString &polku, const Attribuutit &attribuutit, Ok ok, Virhe virhe)
{
    laheta(polku, KpKysely::GET, QVariant(), ok, virhe, attribuutit);
}

void McpKutsu::laheta(const QString &polku, KpKysely::Metodi metodi, const QVariant &data,
                      Ok ok, Virhe virhe, const Attribuutit &attribuutit)
{
    KpKysely* kysely = kpk(polku, metodi);
    if( !kysely ) {
        virhe(tr("Kitsaksessa ei ole avattu kirjanpitoa"));
        return;
    }
    for(const auto& attr : attribuutit)
        kysely->lisaaAttribuutti(attr.first, attr.second);

    McpKutsu* kutsu = new McpKutsu(ok, virhe);
    QPointer<McpKutsu> vahti(kutsu);

    // KpKysely tuhoaa itsensä vastauksen jälkeen. Yhteydet on sidottu
    // kutsu-olioon, joten aikakatkaisun jälkeen myöhästyneet vastaukset ohitetaan.
    connect(kysely, &KpKysely::vastaus, kutsu, [kutsu](QVariant* data) {
        kutsu->valmis(data, QString());
    });
    connect(kysely, &KpKysely::lisaysVastaus, kutsu, [kutsu](const QVariant& data, int) {
        kutsu->valmis(&data, QString());
    });
    connect(kysely, &KpKysely::virhe, kutsu, [kutsu](int koodi, const QString& selitys, QVariant) {
        kutsu->valmis(nullptr, selitys.isEmpty()
                                   ? tr("Kirjanpidon kysely epäonnistui (virhe %1)").arg(koodi)
                                   : tr("Kirjanpidon kysely epäonnistui (virhe %1): %2").arg(koodi).arg(selitys));
    });

    if( data.isValid())
        kysely->kysy(data);
    else
        kysely->kysy();
}

McpKokoaja::McpKokoaja(int maara, std::function<void (const QList<QVariant> &)> valmis, McpKutsu::Virhe virhe)
    : QObject(kp()), jaljella_(maara), valmis_(valmis), virhe_(virhe)
{
    for(int i=0; i < maara; i++)
        tulokset_.append(QVariant());
    if( maara == 0)
        QTimer::singleShot(0, this, &McpKokoaja::tarkasta);
}

McpKutsu::Ok McpKokoaja::okIndeksille(int indeksi)
{
    QPointer<McpKokoaja> vahti(this);
    return [vahti, indeksi](const QVariant& data) {
        if( !vahti || vahti->paattynyt_ ) return;
        vahti->tulokset_[indeksi] = data;
        vahti->jaljella_--;
        vahti->tarkasta();
    };
}

McpKutsu::Virhe McpKokoaja::virheFunktio()
{
    QPointer<McpKokoaja> vahti(this);
    return [vahti](const QString& virhe) {
        if( !vahti || vahti->paattynyt_ ) return;
        vahti->paattynyt_ = true;
        vahti->virhe_(virhe);
        vahti->deleteLater();
    };
}

void McpKokoaja::tarkasta()
{
    if( paattynyt_ || jaljella_ > 0)
        return;
    paattynyt_ = true;
    valmis_(tulokset_);
    deleteLater();
}
