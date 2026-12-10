/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "mcpmaaritys.h"
#include "mcpasetukset.h"
#include "mcppalvelin.h"

#include <QCheckBox>
#include <QSpinBox>
#include <QLineEdit>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QGroupBox>
#include <QClipboard>
#include <QGuiApplication>
#include <QMessageBox>
#include <QFontDatabase>

McpMaaritys::McpMaaritys()
{
    QVBoxLayout* leiska = new QVBoxLayout(this);

    QLabel* esittely = new QLabel(tr(
        "<b>MCP-yhteys</b> antaa tekoälyavustajalle (esim. Claude) pääsyn siihen kirjanpitoon, "
        "joka Kitsaksessa on auki: tilikartta, saldot, tositteet ja budjetit. "
        "Palvelin kuuntelee vain tämän koneen osoitetta 127.0.0.1, ja jokainen pyyntö vaatii alla olevan tunnuksen. "
        "Avustaja näkee samat tiedot kuin sinä, käyttöoikeuksiesi mukaisesti."));
    esittely->setWordWrap(true);
    leiska->addWidget(esittely);

    QGroupBox* palvelin = new QGroupBox(tr("Palvelin"));
    QFormLayout* lomake = new QFormLayout(palvelin);

    kaytossa_ = new QCheckBox(tr("MCP-palvelin käytössä"));
    lomake->addRow(kaytossa_);

    portti_ = new QSpinBox;
    portti_->setRange(1024, 65535);
    lomake->addRow(tr("Portti"), portti_);

    QHBoxLayout* tokenRivi = new QHBoxLayout;
    token_ = new QLineEdit;
    token_->setReadOnly(true);
    token_->setEchoMode(QLineEdit::Password);
    token_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    QPushButton* nayta = new QPushButton(tr("Näytä"));
    nayta->setCheckable(true);
    QPushButton* kopioiToken = new QPushButton(tr("Kopioi"));
    QPushButton* uusi = new QPushButton(tr("Luo uusi"));
    tokenRivi->addWidget(token_, 1);
    tokenRivi->addWidget(nayta);
    tokenRivi->addWidget(kopioiToken);
    tokenRivi->addWidget(uusi);
    lomake->addRow(tr("Tunnus (token)"), tokenRivi);

    tila_ = new QLabel;
    lomake->addRow(tr("Tila"), tila_);
    leiska->addWidget(palvelin);

    QGroupBox* kirjoitus = new QGroupBox(tr("Budjetin kirjoitus"));
    QVBoxLayout* kLeiska = new QVBoxLayout(kirjoitus);
    salliKirjoitus_ = new QCheckBox(tr("Salli avustajan tallentaa budjetteja käynnissä oleville ja tuleville tilikausille"));
    vaadiVahvistus_ = new QCheckBox(tr("Näytä muutokset ja kysy hyväksyntä ennen jokaista tallennusta (suositus)"));
    kLeiska->addWidget(salliKirjoitus_);
    kLeiska->addWidget(vaadiVahvistus_);
    leiska->addWidget(kirjoitus);

    QGroupBox* ohjeet = new QGroupBox(tr("Yhdistäminen"));
    QVBoxLayout* oLeiska = new QVBoxLayout(ohjeet);
    oLeiska->addWidget(new QLabel(tr("Claude Code (aja komentorivillä):")));
    claudeCode_ = new QPlainTextEdit;
    claudeCode_->setReadOnly(true);
    claudeCode_->setMaximumHeight(60);
    claudeCode_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    QPushButton* kopioiCode = new QPushButton(tr("Kopioi komento"));
    oLeiska->addWidget(claudeCode_);
    oLeiska->addWidget(kopioiCode, 0, Qt::AlignLeft);
    oLeiska->addWidget(new QLabel(tr("Claude Desktop (claude_desktop_config.json, vaatii Node.js:n):")));
    claudeDesktop_ = new QPlainTextEdit;
    claudeDesktop_->setReadOnly(true);
    claudeDesktop_->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    QPushButton* kopioiDesktop = new QPushButton(tr("Kopioi asetukset"));
    oLeiska->addWidget(claudeDesktop_);
    oLeiska->addWidget(kopioiDesktop, 0, Qt::AlignLeft);
    QLabel* varoitus = new QLabel(tr("Asetukset sisältävät tunnuksen. Älä jaa niitä muille."));
    varoitus->setStyleSheet("color: palette(mid);");
    oLeiska->addWidget(varoitus);
    leiska->addWidget(ohjeet, 1);

    connect(nayta, &QPushButton::toggled, this, [this](bool on) {
        token_->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password);
    });
    connect(kopioiToken, &QPushButton::clicked, this, [this] { kopioi(token_->text()); });
    connect(uusi, &QPushButton::clicked, this, &McpMaaritys::uusiToken);
    connect(kopioiCode, &QPushButton::clicked, this, [this] { kopioi(claudeCode_->toPlainText()); });
    connect(kopioiDesktop, &QPushButton::clicked, this, [this] { kopioi(claudeDesktop_->toPlainText()); });

    connect(kaytossa_, &QCheckBox::toggled, this, [this] { emit tallennaKaytossa(onkoMuokattu()); });
    connect(salliKirjoitus_, &QCheckBox::toggled, this, [this](bool on) {
        vaadiVahvistus_->setEnabled(on);
        emit tallennaKaytossa(onkoMuokattu());
    });
    connect(vaadiVahvistus_, &QCheckBox::toggled, this, [this] { emit tallennaKaytossa(onkoMuokattu()); });
    connect(portti_, &QSpinBox::valueChanged, this, [this] {
        paivitaOhjeet();
        emit tallennaKaytossa(onkoMuokattu());
    });
    connect(McpPalvelin::instanssi(), &McpPalvelin::tilaMuuttui, this, &McpMaaritys::paivitaTila);
}

bool McpMaaritys::nollaa()
{
    kaytossa_->setChecked(McpAsetukset::kaytossa());
    portti_->setValue(McpAsetukset::portti());
    token_->setText(McpAsetukset::token());
    salliKirjoitus_->setChecked(McpAsetukset::salliKirjoitus());
    vaadiVahvistus_->setChecked(McpAsetukset::vaadiVahvistus());
    vaadiVahvistus_->setEnabled(salliKirjoitus_->isChecked());
    paivitaOhjeet();
    paivitaTila();
    return true;
}

bool McpMaaritys::tallenna()
{
    McpAsetukset::asetaKaytossa(kaytossa_->isChecked());
    McpAsetukset::asetaPortti(portti_->value());
    McpAsetukset::asetaSalliKirjoitus(salliKirjoitus_->isChecked());
    McpAsetukset::asetaVaadiVahvistus(vaadiVahvistus_->isChecked());
    McpPalvelin::instanssi()->paivitaAsetuksista();
    paivitaTila();
    emit tallennaKaytossa(false);
    return true;
}

bool McpMaaritys::onkoMuokattu()
{
    return kaytossa_->isChecked() != McpAsetukset::kaytossa()
        || portti_->value() != McpAsetukset::portti()
        || salliKirjoitus_->isChecked() != McpAsetukset::salliKirjoitus()
        || vaadiVahvistus_->isChecked() != McpAsetukset::vaadiVahvistus();
}

void McpMaaritys::paivitaTila()
{
    McpPalvelin* palvelin = McpPalvelin::instanssi();
    if( palvelin->kaynnissa())
        tila_->setText(tr("Käynnissä: http://127.0.0.1:%1/mcp").arg(palvelin->portti()));
    else if( !palvelin->virhe().isEmpty())
        tila_->setText(tr("Käynnistys epäonnistui: %1").arg(palvelin->virhe()));
    else
        tila_->setText(tr("Pysäytetty"));
}

void McpMaaritys::paivitaOhjeet()
{
    const QString url = QString("http://127.0.0.1:%1/mcp").arg(portti_->value());
    const QString token = token_->text();

    claudeCode_->setPlainText(
        QString("claude mcp add --transport http --scope user kitsas %1 --header \"Authorization: Bearer %2\"")
            .arg(url, token));

    claudeDesktop_->setPlainText(QString(
        "{\n"
        "  \"mcpServers\": {\n"
        "    \"kitsas\": {\n"
        "      \"command\": \"npx\",\n"
        "      \"args\": [\"-y\", \"mcp-remote\", \"%1\", \"--header\", \"Authorization:${KITSAS_AUTH}\"],\n"
        "      \"env\": { \"KITSAS_AUTH\": \"Bearer %2\" }\n"
        "    }\n"
        "  }\n"
        "}").arg(url, token));
}

void McpMaaritys::uusiToken()
{
    if( QMessageBox::question(this, tr("Uusi tunnus"),
            tr("Uuden tunnuksen luominen katkaisee nykyiset yhteydet. "
               "Avustajien asetukset on päivitettävä uudella tunnuksella. Jatketaanko?")) != QMessageBox::Yes)
        return;
    token_->setText(McpAsetukset::uusiToken());
    paivitaOhjeet();
}

void McpMaaritys::kopioi(const QString &teksti)
{
    QGuiApplication::clipboard()->setText(teksti);
}
