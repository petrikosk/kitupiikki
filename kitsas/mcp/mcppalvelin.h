/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#ifndef MCPPALVELIN_H
#define MCPPALVELIN_H

#include <QObject>
#include <QJsonObject>
#include <QByteArray>
#include <QMap>
#include <functional>

class QTcpServer;
class QTcpSocket;
class McpTyokalu;

/**
 * @brief MCP-palvelin (Streamable HTTP, vain POST + JSON-vastaus).
 *
 * Kuuntelee vain osoitetta 127.0.0.1 ja vaatii jokaiseen pyyntöön
 * Authorization: Bearer <token>. Työkalut käyttävät aina sitä kirjanpitoa,
 * joka Kitsaksessa on sillä hetkellä auki.
 */
class McpPalvelin : public QObject
{
    Q_OBJECT
public:
    static McpPalvelin* instanssi();

    /** Käynnistää palvelimen, jos se on asetuksista käytössä (tai pysäyttää, jos ei) */
    void paivitaAsetuksista();

    bool kaynnista();
    void pysayta();
    bool kaynnissa() const;
    int portti() const;
    QString virhe() const { return virhe_; }

    /** Käsittelee yhden JSON-RPC-viestin. Ilmoitukseen vastataan tyhjällä oliolla. */
    void kasitteleRpc(const QJsonObject& viesti, std::function<void(const QJsonObject&)> vastaa);

    QList<McpTyokalu*> tyokalut() const { return tyokalut_; }

signals:
    void tilaMuuttui();
    void tyokaluKutsuttu(const QString& nimi, bool onnistui);

private:
    explicit McpPalvelin(QObject* parent = nullptr);
    ~McpPalvelin();

    void uusiYhteys();
    QJsonObject tyokaluLista() const;
    void kutsuTyokalua(const QJsonObject& params, std::function<void(const QJsonObject&)> tulos);
    bool tyokaluNakyy(const McpTyokalu* tyokalu) const;

    static QJsonObject tekstiTulos(const QString& teksti, bool virhe);

    QTcpServer* palvelin_ = nullptr;
    QList<McpTyokalu*> tyokalut_;
    QString virhe_;

    static McpPalvelin* instanssi__;
};

/**
 * @brief Yksi HTTP-yhteys. Käsittelee pyynnöt yksi kerrallaan (keep-alive tuettu).
 */
class McpYhteys : public QObject
{
    Q_OBJECT
public:
    McpYhteys(QTcpSocket* socket, McpPalvelin* palvelin);

private:
    void lue();
    void kasittele();
    void vastaa(int status, const QByteArray& runko,
                const QByteArray& tyyppi = "application/json",
                const QMap<QByteArray,QByteArray>& otsakkeet = {});
    void vastaaVirhe(int status, const QString& viesti);

    QTcpSocket* socket_;
    McpPalvelin* palvelin_;
    QByteArray puskuri_;
    bool kasittelyssa_ = false;
    bool suljeVastauksenJalkeen_ = false;
};

#endif // MCPPALVELIN_H
