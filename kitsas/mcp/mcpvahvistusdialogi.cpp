/*
   Kitsas MCP -palvelin (oma build)

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.
*/
#include "mcpvahvistusdialogi.h"

#include "db/kirjanpito.h"

#include <QApplication>
#include <QDialogButtonBox>
#include <QFont>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMainWindow>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <memory>

namespace {

QString euroa(qlonglong sentit)
{
    return QLocale().toString(sentit / 100.0, 'f', 2) + QStringLiteral(" €");
}

QTableWidgetItem* lukuSolu(qlonglong sentit, bool etumerkki = false)
{
    QString teksti = euroa(sentit);
    if( etumerkki && sentit > 0)
        teksti.prepend('+');
    QTableWidgetItem* item = new QTableWidgetItem(teksti);
    item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    return item;
}

QTableWidgetItem* tekstiSolu(const QString& teksti)
{
    return new QTableWidgetItem(teksti);
}

QWidget* emoikkuna()
{
    QWidget* aktiivinen = QApplication::activeWindow();
    if( aktiivinen)
        return aktiivinen;
    // Kitsas ei ole aktiivinen sovellus (käyttäjä on todennäköisesti Claudessa):
    // käytetään pääikkunaa
    const QWidgetList ikkunat = QApplication::topLevelWidgets();
    for(QWidget* w : ikkunat) {
        if( qobject_cast<QMainWindow*>(w) && w->isVisible())
            return w;
    }
    for(QWidget* w : ikkunat) {
        if( qobject_cast<QMainWindow*>(w))
            return w;
    }
    return nullptr;
}

} // namespace

void McpVahvistusDialogi::kysyBudjetti(const QString &kirjanpito, const QString &tilikausi,
                                       BudjettiMuutos::Tila tila, const BudjettiMuutos &muutos,
                                       std::function<void (bool)> vastaus, int aikarajaSekuntia)
{
    QWidget* parent = emoikkuna();
    McpVahvistusDialogi* dlg = new McpVahvistusDialogi(parent, kirjanpito, tilikausi, tila, muutos, aikarajaSekuntia);
    dlg->setAttribute(Qt::WA_DeleteOnClose);

    // Vastaus tasan kerran: hyväksyntä, hylkäys, X-painike, Esc, aikaraja tai tuhoutuminen
    auto vastattu = std::make_shared<bool>(false);
    auto vastaaKerran = [vastattu, vastaus](bool hyvaksytty) {
        if( *vastattu)
            return;
        *vastattu = true;
        if( vastaus)
            vastaus(hyvaksytty);
    };

    QObject::connect(dlg, &QDialog::finished, qApp, [vastaaKerran](int tulos) {
        vastaaKerran(tulos == QDialog::Accepted);
    });
    QObject::connect(dlg, &QObject::destroyed, qApp, [vastaaKerran]() {
        vastaaKerran(false);
    });
    // Jos kirjanpito vaihtuu dialogin aikana, tallennus perutaan
    QObject::connect(kp(), &Kirjanpito::tietokantaVaihtui, dlg, &QDialog::reject);

    if( parent && parent->isMinimized())
        parent->setWindowState((parent->windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);

    dlg->open();
    dlg->raise();
    dlg->activateWindow();
    QApplication::alert(dlg);
}

McpVahvistusDialogi::McpVahvistusDialogi(QWidget *parent, const QString &kirjanpito, const QString &tilikausi,
                                         BudjettiMuutos::Tila tila, const BudjettiMuutos &muutos,
                                         int aikarajaSekuntia)
    : QDialog(parent), jaljella_(qMax(1, aikarajaSekuntia))
{
    setWindowTitle(tr("Vahvista budjetin tallennus (MCP)"));
    setWindowFlag(Qt::WindowStaysOnTopHint, true);
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(820, 560);

    QVBoxLayout* leiska = new QVBoxLayout(this);

    QLabel* otsikko = new QLabel(
        tr("<b>Tekoälyavustaja pyytää tallentamaan budjetin MCP-yhteyden kautta.</b><br>"
           "Tarkista muutokset. Budjetti tallennetaan vain, jos valitset <i>Tallenna budjetti</i>."));
    otsikko->setWordWrap(true);
    leiska->addWidget(otsikko);

    const QString tilaTeksti = tila == BudjettiMuutos::Korvaa
        ? tr("<span style='color:#b00000'><b>Korvaa</b>: koko tilikauden nykyinen budjetti korvataan alla olevilla riveillä "
             "(rivit, joita ei ole annettu, poistetaan).</span>")
        : tr("<b>Yhdistä</b>: vain alla luetellut rivit muuttuvat, muu budjetti säilyy ennallaan.");

    QLabel* tiedot = new QLabel(
        tr("<table>"
           "<tr><td>Kirjanpito:&nbsp;</td><td><b>%1</b></td></tr>"
           "<tr><td>Tilikausi:&nbsp;</td><td><b>%2</b></td></tr>"
           "<tr><td>Tallennustapa:&nbsp;</td><td>%3</td></tr>"
           "<tr><td>Muutettuja rivejä:&nbsp;</td><td><b>%4</b></td></tr>"
           "</table>")
            .arg(kirjanpito.toHtmlEscaped(), tilikausi.toHtmlEscaped(), tilaTeksti,
                 QString::number(muutos.muutokset().size())));
    tiedot->setTextFormat(Qt::RichText);
    tiedot->setWordWrap(true);
    leiska->addWidget(tiedot);

    // Muutostaulukko
    const QList<BudjettiMuutos::Muutos> muutokset = muutos.muutokset();
    QTableWidget* taulu = new QTableWidget(static_cast<int>(muutokset.size()), 6, this);
    taulu->setHorizontalHeaderLabels({tr("Tili"), tr("Tilin nimi"), tr("Kohdennus"),
                                      tr("Vanha"), tr("Uusi"), tr("Muutos")});
    taulu->setEditTriggers(QAbstractItemView::NoEditTriggers);
    taulu->setSelectionBehavior(QAbstractItemView::SelectRows);
    taulu->verticalHeader()->hide();
    taulu->setAlternatingRowColors(true);
    for(int i = 0; i < muutokset.size(); i++) {
        const BudjettiMuutos::Muutos& m = muutokset.at(i);
        QTableWidgetItem* tiliSolu = tekstiSolu(QString::number(m.tili));
        tiliSolu->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        taulu->setItem(i, 0, tiliSolu);
        taulu->setItem(i, 1, tekstiSolu(m.tilinNimi));
        taulu->setItem(i, 2, tekstiSolu(m.kohdennus == 0 && m.kohdennuksenNimi.isEmpty()
                                         ? tr("Yleinen") : m.kohdennuksenNimi));
        taulu->setItem(i, 3, lukuSolu(m.vanha));
        taulu->setItem(i, 4, lukuSolu(m.uusi));
        taulu->setItem(i, 5, lukuSolu(m.erotus(), true));
        if( m.uusi == 0) {
            // Poistuva rivi korostetaan
            taulu->item(i, 4)->setText(tr("poistetaan"));
            for(int s = 0; s < 6; s++) {
                QFont f = taulu->item(i, s)->font();
                f.setStrikeOut(s != 4);
                taulu->item(i, s)->setFont(f);
            }
        }
    }
    taulu->resizeColumnsToContents();
    taulu->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    leiska->addWidget(taulu, 1);

    // Kokonaissummat
    const BudjettiMuutos::Summat ennen = muutos.summatEnnen();
    const BudjettiMuutos::Summat jalkeen = muutos.summatJalkeen();
    auto summaRivi = [](const QString& nimi, qlonglong e, qlonglong j, bool lihava = false) {
        const QString ero = (j - e > 0 ? QStringLiteral("+") : QString()) + euroa(j - e);
        const QString rivi = QStringLiteral("<tr><td>%1</td><td align='right'>&nbsp;%2</td>"
                                            "<td align='right'>&nbsp;%3</td><td align='right'>&nbsp;%4</td></tr>")
                                 .arg(nimi, euroa(e), euroa(j), ero);
        return lihava ? QString(rivi).replace(QStringLiteral("<td"), QStringLiteral("<td style='font-weight:bold'")) : rivi;
    };
    QString summaHtml = tr("<table cellspacing='2'>"
                           "<tr><th></th><th align='right'>&nbsp;Ennen</th><th align='right'>&nbsp;Jälkeen</th>"
                           "<th align='right'>&nbsp;Muutos</th></tr>");
    summaHtml += summaRivi(tr("Tulot"), ennen.tulot, jalkeen.tulot);
    summaHtml += summaRivi(tr("Menot"), ennen.menot, jalkeen.menot);
    if( ennen.muut || jalkeen.muut)
        summaHtml += summaRivi(tr("Muut tulostilit"), ennen.muut, jalkeen.muut);
    summaHtml += summaRivi(tr("Budjetoitu tulos"), ennen.tulos(), jalkeen.tulos(), true);
    summaHtml += QStringLiteral("</table>");
    summaHtml += tr("<small>Kitsaksen budjetissa tulot ovat positiivisia ja menot negatiivisia; "
                    "tulos on kaikkien rivien summa. Summat koskevat koko tilikautta kaikilta kohdennuksilta.</small>");
    QLabel* summat = new QLabel(summaHtml);
    summat->setTextFormat(Qt::RichText);
    summat->setWordWrap(true);
    leiska->addWidget(summat);

    if( !muutos.varoitukset().isEmpty()) {
        QStringList rivit;
        for(const QString& v : muutos.varoitukset())
            rivit.append(v.toHtmlEscaped());
        QLabel* varoitukset = new QLabel(tr("<b>Huomautuksia:</b><br>") + rivit.join("<br>"));
        varoitukset->setTextFormat(Qt::RichText);
        varoitukset->setWordWrap(true);
        varoitukset->setStyleSheet("color: #8a5a00;");
        leiska->addWidget(varoitukset);
    }

    laskuriLabel_ = new QLabel(this);
    laskuriLabel_->setWordWrap(true);
    leiska->addWidget(laskuriLabel_);

    QDialogButtonBox* napit = new QDialogButtonBox(this);
    QPushButton* tallenna = napit->addButton(tr("Tallenna budjetti"), QDialogButtonBox::AcceptRole);
    QPushButton* peruuta = napit->addButton(tr("Peruuta"), QDialogButtonBox::RejectRole);
    tallenna->setAutoDefault(false);
    tallenna->setDefault(false);
    peruuta->setAutoDefault(true);
    peruuta->setDefault(true);          // Enter ei tallenna vahingossa
    connect(napit, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(napit, &QDialogButtonBox::rejected, this, &QDialog::reject);
    leiska->addWidget(napit);
    peruuta->setFocus();

    // Aikaraja: MCP-palvelin katkaisee työkalun 120 sekunnissa, joten dialogi
    // sulkeutuu itsestään ennen sitä (tallentamatta).
    laskuri_ = new QTimer(this);
    laskuri_->setInterval(1000);
    connect(laskuri_, &QTimer::timeout, this, [this] {
        jaljella_--;
        if( jaljella_ <= 0) {
            laskuri_->stop();
            reject();
            return;
        }
        paivitaLaskuri();
    });
    laskuri_->start();
    paivitaLaskuri();
}

void McpVahvistusDialogi::paivitaLaskuri()
{
    laskuriLabel_->setText(
        tr("Vastaa %1 sekunnin kuluessa (MCP-pyynnön aikaraja on 2 minuuttia). "
           "Jos et vastaa, ikkuna sulkeutuu eikä budjettia tallenneta.").arg(jaljella_));
}
