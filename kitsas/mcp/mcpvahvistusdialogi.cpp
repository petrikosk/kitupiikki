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
#include <QBrush>
#include <QColor>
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
#include <QElapsedTimer>
#include <memory>

namespace {

int avoimiaDialogeja = 0;
QElapsedTimer viimeksiSuljettu;   // käynnissä, kun yksikin dialogi on suljettu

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

QString McpVahvistusDialogi::euroa(qlonglong sentit)
{
    return QLocale().toString(sentit / 100.0, 'f', 2) + QStringLiteral(" €");
}

bool McpVahvistusDialogi::odottaaKayttajaa(int jalkiaikaSekuntia)
{
    if( avoimiaDialogeja > 0)
        return true;
    return viimeksiSuljettu.isValid() && viimeksiSuljettu.elapsed() < qint64(jalkiaikaSekuntia) * 1000;
}

McpVahvistusDialogi::~McpVahvistusDialogi()
{
    avoimiaDialogeja--;
    viimeksiSuljettu.start();
}

void McpVahvistusDialogi::kysy(const McpVahvistus &vahvistus, std::function<void (bool)> vastaus, int aikarajaSekuntia)
{
    QWidget* parent = emoikkuna();
    McpVahvistusDialogi* dlg = new McpVahvistusDialogi(parent, vahvistus, aikarajaSekuntia);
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
    // Jos kirjanpito vaihtuu dialogin aikana, muutos perutaan
    QObject::connect(kp(), &Kirjanpito::tietokantaVaihtui, dlg, &QDialog::reject);

    if( parent && parent->isMinimized())
        parent->setWindowState((parent->windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);

    dlg->open();
    dlg->raise();
    dlg->activateWindow();
    QApplication::alert(dlg);
}

void McpVahvistusDialogi::kysyBudjetti(const QString &kirjanpito, const QString &tilikausi,
                                       BudjettiMuutos::Tila tila, const BudjettiMuutos &muutos,
                                       std::function<void (bool)> vastaus, int aikarajaSekuntia)
{
    McpVahvistus v;
    v.ikkunanOtsikko = tr("Vahvista budjetin tallennus (MCP)");
    v.johdanto = tr("<b>Tekoälyavustaja pyytää tallentamaan budjetin MCP-yhteyden kautta.</b><br>"
                    "Tarkista muutokset. Budjetti tallennetaan vain, jos valitset <i>Tallenna budjetti</i>.");
    v.tiedot = {
        {tr("Kirjanpito"), kirjanpito},
        {tr("Tilikausi"), tilikausi},
        {tr("Tallennustapa"), tila == BudjettiMuutos::Korvaa
              ? tr("KORVAA: koko tilikauden nykyinen budjetti korvataan (rivit, joita ei ole annettu, poistetaan)")
              : tr("Yhdistä: vain luetellut rivit muuttuvat, muu budjetti säilyy")},
        {tr("Muutettuja rivejä"), QString::number(muutos.muutokset().size())}
    };
    v.sarakkeet = {tr("Tili"), tr("Tilin nimi"), tr("Kohdennus"), tr("Vanha"), tr("Uusi"), tr("Muutos")};
    v.oikealleSarakkeet = {0, 3, 4, 5};
    for(const BudjettiMuutos::Muutos& m : muutos.muutokset()) {
        const qlonglong ero = m.erotus();
        v.rivit.append({ QString::number(m.tili), m.tilinNimi,
                         m.kohdennus == 0 && m.kohdennuksenNimi.isEmpty() ? tr("Yleinen") : m.kohdennuksenNimi,
                         euroa(m.vanha),
                         m.uusi == 0 ? tr("poistetaan") : euroa(m.uusi),
                         (ero > 0 ? QStringLiteral("+") : QString()) + euroa(ero) });
        v.tyylit.append(m.uusi == 0 ? McpVahvistus::Poistetaan
                        : m.vanha == 0 ? McpVahvistus::Lisataan : McpVahvistus::Muutetaan);
    }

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
    v.lisatieto = summaHtml;
    v.varoitukset = muutos.varoitukset();
    v.hyvaksyNappi = tr("Tallenna budjetti");

    kysy(v, vastaus, aikarajaSekuntia);
}

McpVahvistusDialogi::McpVahvistusDialogi(QWidget *parent, const McpVahvistus &v, int aikarajaSekuntia)
    : QDialog(parent), jaljella_(qMax(1, aikarajaSekuntia))
{
    avoimiaDialogeja++;
    setWindowTitle(v.ikkunanOtsikko.isEmpty() ? tr("Vahvista muutos (MCP)") : v.ikkunanOtsikko);
    setWindowFlag(Qt::WindowStaysOnTopHint, true);
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    resize(900, 580);

    QVBoxLayout* leiska = new QVBoxLayout(this);

    QLabel* otsikko = new QLabel(v.johdanto);
    otsikko->setTextFormat(Qt::RichText);
    otsikko->setWordWrap(true);
    leiska->addWidget(otsikko);

    if( !v.tiedot.isEmpty()) {
        QString html = QStringLiteral("<table>");
        for(const auto& tieto : v.tiedot)
            html += QStringLiteral("<tr><td>%1:&nbsp;</td><td><b>%2</b></td></tr>")
                        .arg(tieto.first.toHtmlEscaped(), tieto.second.toHtmlEscaped());
        html += QStringLiteral("</table>");
        QLabel* tiedot = new QLabel(html);
        tiedot->setTextFormat(Qt::RichText);
        tiedot->setWordWrap(true);
        leiska->addWidget(tiedot);
    }

    if( !v.sarakkeet.isEmpty()) {
        QTableWidget* taulu = new QTableWidget(static_cast<int>(v.rivit.size()),
                                               static_cast<int>(v.sarakkeet.size()), this);
        taulu->setHorizontalHeaderLabels(v.sarakkeet);
        taulu->setEditTriggers(QAbstractItemView::NoEditTriggers);
        taulu->setSelectionBehavior(QAbstractItemView::SelectRows);
        taulu->verticalHeader()->hide();
        taulu->setWordWrap(true);
        for(int r = 0; r < v.rivit.size(); r++) {
            const QStringList& rivi = v.rivit.at(r);
            const McpVahvistus::RivinTyyli tyyli = r < v.tyylit.size() ? v.tyylit.at(r) : McpVahvistus::Normaali;
            for(int s = 0; s < v.sarakkeet.size(); s++) {
                QTableWidgetItem* item = new QTableWidgetItem(rivi.value(s));
                if( v.oikealleSarakkeet.contains(s))
                    item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
                QFont f = item->font();
                switch (tyyli) {
                case McpVahvistus::Lisataan:
                    item->setBackground(QBrush(QColor(220, 245, 220)));
                    item->setForeground(QBrush(Qt::black));
                    break;
                case McpVahvistus::Poistetaan:
                    f.setStrikeOut(true);
                    item->setBackground(QBrush(QColor(250, 220, 220)));
                    item->setForeground(QBrush(Qt::black));
                    break;
                case McpVahvistus::Muutetaan:
                    item->setBackground(QBrush(QColor(255, 245, 210)));
                    item->setForeground(QBrush(Qt::black));
                    break;
                default:
                    break;
                }
                item->setFont(f);
                taulu->setItem(r, s, item);
            }
        }
        taulu->resizeColumnsToContents();
        taulu->horizontalHeader()->setStretchLastSection(true);
        leiska->addWidget(taulu, 1);

        QLabel* selite = new QLabel(tr("<small>Värit: <span style='background:#dcf5dc'>&nbsp;lisätään&nbsp;</span> "
                                       "<span style='background:#fff5d2'>&nbsp;muutetaan&nbsp;</span> "
                                       "<span style='background:#fadcdc'>&nbsp;poistetaan&nbsp;</span></small>"));
        selite->setTextFormat(Qt::RichText);
        leiska->addWidget(selite);
    }

    if( !v.lisatieto.isEmpty()) {
        QLabel* lisa = new QLabel(v.lisatieto);
        lisa->setTextFormat(Qt::RichText);
        lisa->setWordWrap(true);
        leiska->addWidget(lisa);
    }

    if( !v.varoitukset.isEmpty()) {
        QStringList rivit;
        for(const QString& varoitus : v.varoitukset)
            rivit.append(varoitus.toHtmlEscaped());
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
    QPushButton* hyvaksy = napit->addButton(v.hyvaksyNappi.isEmpty() ? tr("Hyväksy muutos") : v.hyvaksyNappi,
                                            QDialogButtonBox::AcceptRole);
    QPushButton* peruuta = napit->addButton(tr("Peruuta"), QDialogButtonBox::RejectRole);
    pysaytaNappi_ = napit->addButton(tr("Pysäytä aikaraja"), QDialogButtonBox::ActionRole);
    pysaytaNappi_->setToolTip(tr("Pysäyttää laskurin, jotta voit tarkistaa rivit rauhassa. "
                                 "Ikkuna pysyy auki, kunnes hyväksyt tai peruutat."));
    pysaytaNappi_->setAutoDefault(false);
    connect(pysaytaNappi_, &QPushButton::clicked, this, &McpVahvistusDialogi::pysaytaAikaraja);
    hyvaksy->setAutoDefault(false);
    hyvaksy->setDefault(false);
    peruuta->setAutoDefault(true);
    peruuta->setDefault(true);          // Enter ei hyväksy vahingossa
    connect(napit, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(napit, &QDialogButtonBox::rejected, this, &QDialog::reject);
    leiska->addWidget(napit);
    peruuta->setFocus();

    // Aikaraja: dialogi sulkeutuu itsestään (muuttamatta mitään), ellei
    // käyttäjä pysäytä laskuria. MCP-palvelin ei katkaise työkalua, kun
    // vahvistus on auki (ks. odottaaKayttajaa).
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
    if( pysaytetty_) {
        laskuriLabel_->setText(
            tr("<b>Aikaraja on pysäytetty.</b> Tarkista muutokset rauhassa ja valitse lopuksi "
               "hyväksyntä tai Peruuta. Jos avustajan pyyntö ehtii sillä välin aikakatkaista "
               "avustajan päässä, tarkista lopputulos Kitsaksesta ennen kuin pyydät toistamaan muutoksen."));
        return;
    }
    laskuriLabel_->setText(
        tr("Vastaa %1 sekunnin kuluessa tai pysäytä aikaraja. "
           "Jos et vastaa, ikkuna sulkeutuu eikä mitään muuteta.").arg(jaljella_));
}

void McpVahvistusDialogi::pysaytaAikaraja()
{
    if( pysaytetty_)
        return;
    pysaytetty_ = true;
    laskuri_->stop();
    pysaytaNappi_->setEnabled(false);
    laskuriLabel_->setTextFormat(Qt::RichText);
    paivitaLaskuri();
}
