# Kitsas

> **Muokattu versio (MCP-build).** Tämä haara (`mcp-server`) on muokattu versio
> Kitsaksesta. Kitsas Oy ei tarjoa mitään tukea tälle muokatulle ohjelmistolle.
> Virheistä ja kysymyksistä ilmoita tämän repositorion kautta.
>
> Muutokset alkuperäiseen (joulukuu 2026):
> - Sisäänrakennettu MCP-palvelin (Model Context Protocol) tekoälyavustajia varten,
>   hakemisto [`kitsas/mcp`](kitsas/mcp), suunnitelma ja tila
>   [`kitsas/mcp/SUUNNITELMA.md`](kitsas/mcp/SUUNNITELMA.md)
> - MCP-yhteyden asetussivu (`kitsas/maaritys/maarityssivu.*`) ja palvelimen
>   käynnistys (`kitsas/kitupiikkiikkuna.cpp`), muokattua versiota koskeva ilmoitus
>   aloitussivulla ja ikkunan otsikossa
> - Windows-käännös MSVC:llä (`kaanna-msvc.bat`, `kitsas/kitsas.pro`)
> - Paketointi ja julkaisu: [`asennus/`](asennus), [`.github/workflows/release.yml`](.github/workflows/release.yml)
>
> Valmiit paketit (Windows-asennusohjelma, Fedora-RPM) ja niitä vastaava lähdekoodi
> löytyvät tämän repositorion [Releases](https://github.com/petrikosk/kitupiikki/releases)-sivulta.

Ykkösversio julkaistu nimellä [Kitupiikki](https://kitupiikki.info)

![Kitsas](https://raw.githubusercontent.com/artoh/kitupiikki/master/kitsas/pic/kitsas150.png)

[![versio](https://img.shields.io/github/release/artoh/kitupiikki.svg?label=Julkaistu%20versio)](https://github.com/artoh/kitupiikki/releases)
[![versio](https://img.shields.io/github/release/artoh/kitupiikki/all.svg?label=Esiversio)](https://github.com/artoh/kitupiikki/releases)

**Finnish bookkeeping software for small organisations**

Comments, variable names, documentations and the software itself are, of course, in Finnish only!

**Suomalainen avoimen lähdekoodin kirjanpito-ohjelma**

Kotisivu [kitsas.fi](https://kitsas.fi)   
Käyttöohjeet [kitsas.fi/docs](https://kitsas.fi/docs)


## Tavoitteet

- helppokäyttöisyys
- tositteiden sähköinen käsittely pdf-muodossa
- sähköisen arkiston muodostaminen
- sisäänrakennettu laskutus
- muodostaan tuloslaskelman, taseen, tase-erittelyn

Kirjanpito on mahdollista tallentaa joko omalle tietokoneelle SQLite-muodossa, tai käyttää Kitsas Oy:n palvelinta (maksullinen palvelu), jolloin käytettävissä on myös suuri joukko lisätoimintoja.

## Vaatimukset
Kitsas käyttää [Qt-kirjastoa](https://qt.io) versio vähintään 6.4 (Kaikki ominaisuudet 6.8). Käytössä on mm. QtWidgets, QtPdf ja QtWebEngine -moduulit.

Zip-tiedostojen käsittelyyn käytetään [libzip](https://libzip.org)-kirjastoa.

Lataa ja asenna Qt-kirjastot osoitteesta https://qt.io/download.

Linuxissa poppler on helppo asentaa järjestelmään:

    sudo apt-get install libpoppler-qt5-1 libpoppler-qt5-dev

ja libzip

    sudo apt-get install libzip-dev

## Kääntäminen

Kitsas käyttää QMakea. Kääntäminen on helpointa tehdä [QtCreatorin](http://doc.qt.io/qtcreator/) ympäristössä. Komentorivillä kääntyy komennoilla

    qmake kitupiikki.pro && make qmake_all
    make


## Ylläpitäjä

Arto Hyvättinen <arto@kitsas.fi>

## Lisenssi

GNU General Public License 3 - katso [LICENSE](https://raw.githubusercontent.com/artoh/kitupiikki/master/LICENSE) seuraavilla lisenssin mukaisilla lisäehdoilla:

Jaettaessa muokatuksi ohjelmisto on

-  ohjelmisto merkittävä selkeästi muutetuksi
-  esitettävä selkeästi, ettei Kitsas Oy tarjoa mitään tukea muokatulle ohjelmistolle
- vältettävä käytettämästä Kitsas Oy:n nimeä muokatun ohjelmiston yhteydessä
