# Kitsas MCP – suunnitelma (oma build)

**Tavoite:** oma Kitsas-build, jonka sisällä toimii MCP-serveri. MCP näyttää aina sen
kirjanpidon, joka ohjelmassa on **sillä hetkellä auki** – oli se Kitsas-pilvessä tai paikallinen
`.kitsas`-tiedosto. Työkaluilla luetaan kirjanpitoa (tilit, saldot, tositteet, viennit) ja
luetaan sekä kirjoitetaan budjetteja tulevalle tilikaudelle.

- Fork: `petrikosk/kitupiikki`, kehityshaara `mcp-server`, upstream `artoh/kitupiikki`.
- Muutoksia ei tarjota upstreamiin. Kitsas on GPL-3, joten myös fork on GPL-3.

---

## 1. Arkkitehtuuri

Kitsaksessa kaikki data kulkee REST-tyylisten **reittien** kautta: `kpk("/polku", metodi)` palauttaa
`KpKysely`-olion, jonka avoin yhteys (`kp()->yhteysModel()`) toteuttaa joko pilven HTTP-kutsuna
(`PilviKysely`) tai paikallisena SQL:nä (`SQLiteKysely` + `sqlite/routes/*`). Reitit ja
JSON-muodot ovat molemmissa samat.

**MCP-työkalut kutsuvat samoja reittejä kuin käyttöliittymä** → tallennustavasta riippumattomuus
saadaan ilmaiseksi, eikä tietokantalogiikkaa kopioida.

```
 Claude Code / Claude Desktop
        │  HTTP POST 127.0.0.1:<portti>/mcp   (Bearer-token)
 ┌──────▼──────────────────── Kitsas.exe (oma build) ─────────────────┐
 │ kitsas/mcp/                                                        │
 │   McpPalvelin   QTcpServer + minimaalinen HTTP/1.1 + JSON-RPC 2.0  │
 │   McpTyokalut   tools/list, tools/call → työkaluluokat             │
 │   tyokalut/     Kirjanpito, Tilit, Saldot, Tositteet, Budjetti     │
 ├────────────────────────────────────────────────────────────────────┤
 │ kpk("/saldot") ... kp()->tilit(), kp()->tilikaudet() (olemassa)    │
 ├──────────────────────────────┬─────────────────────────────────────┤
 │ PilviModel → api.kitsas.fi   │ SQLiteModel → oma.kitsas            │
 └──────────────────────────────┴─────────────────────────────────────┘
```

### Kuljetus (transport)
GUI-sovellusta ei voi käynnistää stdio-MCP:nä (Claude avaisi uuden ikkunan), joten Kitsas kuuntelee
**Streamable HTTP** -kuljetusta osoitteessa `http://127.0.0.1:<portti>/mcp`:

- Vain `POST` + `application/json`-vastaus (SSE-virtaa ei tarvita; spesifikaatio sallii tämän).
- Sidotaan pelkästään `127.0.0.1`:hen, ja jokaisessa pyynnössä vaaditaan
  `Authorization: Bearer <token>`. Token luodaan satunnaisesti ja näytetään asetuksissa.
  Lisäksi tarkistetaan `Origin`-otsake (DNS rebinding -suoja).
- Toteutus `QTcpServer`illa ilman `QHttpServer`-moduulia, jotta MXE-ristiinkäännös ei tarvitse
  uusia Qt-moduuleja. Pieni HTTP-jäsennin: request line, otsakkeet, `Content-Length`-runko.
- Claude Code: `"type": "http"` + `headers`. Claude Desktop: `npx mcp-remote` -silta
  (stdio → HTTP), tai myöhemmin pieni oma silta.

### Asynkronisuus ja säikeet
`KpKysely` on asynkroninen (signaali `vastaus`/`virhe`) ja toimii pääsäikeessä. MCP-palvelin
pyörii samassa tapahtumasilmukassa: pyyntö jäsennetään → työkalu käynnistää 1–n reittikutsua →
vastaus kirjoitetaan sokettiin, kun kaikki kutsut ovat valmiita. Apuna pieni `McpTehtava`-luokka,
joka kokoaa rinnakkaiset kyselyt yhteen ja hoitaa aikakatkaisun (esim. 30 s) ja virheet.
UI ei jäädy, koska mitään ei odoteta synkronisesti.

### Mikä kirjanpito on auki?
- Työkalut käyttävät aina `kp()`:n nykyistä yhteyttä. Jos kirjanpitoa ei ole auki, palautetaan
  selkeä virhe ("Avaa kirjanpito Kitsaksessa").
- Jokainen vastaus sisältää kirjanpidon nimen ja tunnisteen, jotta avustaja huomaa vaihdon.
- Kun käyttäjä vaihtaa kirjanpitoa, käynnissä olevat pyynnöt perutaan (virhe: kirjanpito vaihtui).

### Käyttöoikeudet
Pilvessä käyttäjällä on oikeusmaski (`YhteysModel::Oikeus`). MCP noudattaa samoja oikeuksia kuin UI:
- Tositteet ja viennit: `TOSITE_SELAUS`.
- Saldot ja raportit: `RAPORTIT`.
- Budjetin luku ja kirjoitus: `BUDJETTI`.
Ilman oikeutta työkalu ei näy `tools/list`-vastauksessa lainkaan.

---

## 2. MCP-työkalut

Rahasummat euroina (2 desimaalia), päivämäärät ISO-muodossa, listat sivutettuja (`raja`, `siirtyma`).

### Lukutyökalut

| Työkalu | Parametrit | Toteutus |
|---|---|---|
| `kirjanpito_tiedot` | – | `kp()->asetukset()`, `kp()->tilikaudet()`, tyyppi pilvi/paikallinen, `tilitpaatetty()`, käyttöoikeudet |
| `tilikaudet` | – | `kp()->tilikaudet()` + onko budjettia |
| `tilit` | `haku?`, `tyyppi?`, `vain_kaytossa=true` | `kp()->tilit()` (välimuistissa, ei reittikutsua) |
| `kohdennukset` | `tyyppi?` | `kp()->kohdennukset()` |
| `saldot` | `pvm`, `raportti=tase\|tuloslaskelma\|kaikki`, `kohdennus?`, `alkupvm?` | `GET /saldot` |
| `tilin_viennit` | `tili`, `alkupvm`, `loppupvm`, `raja`, `siirtyma` | `GET /viennit` |
| `tositteet` | `alkupvm`, `loppupvm`, `tyyppi?`, `kumppani?`, `haku?`, `raja`, `siirtyma` | `GET /tositteet` |
| `tosite` | `id` tai `tunniste`+`tilikausi` | `GET /tositteet/{id}` (viennit, liitteiden nimet) |
| `budjetti` | `tilikausi`, `kohdennus?`, `erittely=false` | `GET /budjetti/{alkaa}[?kohdennukset]` |
| `budjettivertailu` | `tilikausi`, `kohdennus?`, `loppupvm?` | budjetti + `GET /saldot?tuloslaskelma` → erotus ja % |
| `tase_erat` | `pvm?`, `tili?`, `vain_ongelmat?` | tasetilien saldot, eritellyt ja erittelemättömät osuudet, avoimet erät ja havainnot |
| `eran_viennit` | `tili`, `era_id` | erän viennit ja juokseva saldo |
| `tarkasta_kirjanpito` | `tilikausi?`, `tarkastukset?` | virheiden ja epäilyttävien kirjausten etsintä (tase, tasapaino, tilit, etumerkit, tuplat, liitteet, erät, ALV, numerointi) |
| `budjetti_pohja` | `lahde=budjetti\|toteuma`, `lahde_tilikausi`, `kohde_tilikausi`, `kerroin=1.0`, `pyoristys=0` | budjettiehdotus (ei tallenna) |
| `liite` | `liite_id` tai `tosite_id`+`indeksi`/`nimi`, `sivut?`, `kuvat?`, `dpi?`, `teksti?`, `tulkitse=tiliote\|lasku?` | `GET /liitteet/{id}`. PDF:stä teksti ja sivukuvat (QtPdf), kuvaliitteet MCP-kuvina (`McpTulos::lisasisalto`), tulkinta Kitsaksen tiliote- ja laskutuojilla |
| `tiliote` | `tosite_id` tai `tili`+`alkupvm`+`loppupvm` | tiliotteen rivit ja vastaviennit, kohdistustila, harmaat rivit, pisteytetyt kohdistusehdotukset avoimiin eriin, liitteet |
| `projekti` | `kohdennus`, `tilikausi?`, `kaikki_kaudet?`, `viennit?` | kohdennuksen toteuma ja budjetti tileittäin ja kausittain, viennit (`/saldot`, `/budjetti`, `/viennit` kohdennuksella) |

### Kirjoitustyökalut

| Työkalu | Toiminta |
|---|---|
| `budjetti_kirjoita` | budjetin yhdistäminen tai korvaaminen, `PUT /budjetti/{alkaa}` |
| `erat_kohdista` | viennin siirto erään, uudeksi eräksi tai erittelemättömiin (tase-erien selvittely) |
| `tosite_korjaa` | olemassa olevan tositteen vientien korjaus (tili, summa, kohdennus, ALV, erä, selite, pvm) |
| `korjaustosite_luo` | uusi muistio- eli korjaustosite |
| `tosite_lisaa` | uusi meno-, tulo-, siirto-, muistio- tai tiliotetosite, laskutiedot ja liitteet paikallisista tiedostoista |
| `tiliote_kohdista` | tiliotteen rivien kohdistus avoimiin eriin tai tileille (myös jaetut rivit) |
| `kohdennus_luo` | kustannuspaikan, projektin tai merkkauksen luonti ja muokkaus (`POST/PUT /kohdennukset`) |
| `kohdenna` | viennin kohdennus projektille tai kustannuspaikalle sekä merkkausten lisäys ja poisto |

Tositteet muokataan Kitsaksen omalla `Tosite`-luokalla (`mcp/tositemuokkaus.*`): lataa → muuta → tallenna.
Tallennusmuoto on siis sama kuin käyttöliittymässä, ja muokkaus toimii sekä pilvessä että paikallisessa
tietokannassa. Kitsaksen oma erien selvittäjä (`/erat`-PATCH, `/erat/selvittely`) toimii vain pilvessä,
joten sitä ei käytetä.

Kirjoituksen turvamekanismit (kaikki kirjoittavat työkalut):

1. **Kuivaharjoitus on oletus.** Työkalu laskee muutokset ja palauttaa ne tallentamatta mitään.
2. **Vahvistus Kitsaksessa on pakollinen.** Ennen jokaista tallennusta Kitsas näyttää dialogin,
   jossa muutokset ovat taulukkona (lisätään, muutetaan, poistetaan). Tallennus tehdään vain, jos
   käyttäjä hyväksyy. Vahvistusta ei voi ohittaa asetuksista. Dialogi sulkeutuu 90 sekunnissa
   tallentamatta, ellei käyttäjä paina "Pysäytä aikaraja". Se perutaan myös, jos avoin
   kirjanpito vaihtuu. Palvelimen 120 sekunnin työkaluaikakatkaisu odottaa niin kauan kuin
   vahvistus on auki, ja vielä minuutin sen sulkemisen jälkeen (tallennus).
3. Lukittuun kauteen (`pvm <= kp()->tilitpaatetty()`) ei kirjoiteta.
4. Tositteiden pitää olla tasapainossa (debet = kredit), ja tilien ja kohdennusten pitää olla olemassa.
5. Ennen tallennusta alkuperäinen data tallennetaan JSON-varmuuskopioksi
   (`AppDataLocation/mcp-budjetit/…` ja `AppDataLocation/mcp-varmuuskopiot/…`). Tallennuksen
   jälkeen data luetaan takaisin ja tarkistetaan.
6. Kirjoitustyökalut toimivat, kun "Salli avustajan ehdottaa muutoksia" on päällä (oletuksena
   päällä, koska jokainen muutos hyväksytään vahvistusikkunassa; käyttäjä voi kytkeä pois). Myös
   käyttäjän oikeudet (`YhteysModel`) tarkistetaan.
7. Jokainen työkalukutsu kirjataan lokiin (`qInfo`).

Uuden tilikauden luonti ei kuulu tähän versioon. Jos kohdekautta ei ole, työkalu ohjeistaa
luomaan sen Kitsaksessa (Asetukset → Tilikaudet).

---

## 3. Käyttöliittymä

- **Asetussivu "MCP-yhteys"** (`maaritys/`): ota käyttöön, portti (oletus 7387), token
  (näytä, kopioi, uusi) ja salli muutosehdotukset. Lisäksi valmiit konfiguraatiopätkät
  Claude Codelle ja Claude Desktopille kopioitavaksi.
- **Vahvistusdialogi** (`McpVahvistusDialogi::kysy`), yleinen kaikille kirjoittaville työkaluille.
- Tilarivin ilmaisinta ei toteutettu. Tila näkyy asetussivulla, ja tallennukset ilmoitetaan `kp()->onni()`-viestinä.

Asetukset tallennetaan `kp()->settings()`:iin ryhmään `MCP/`, eli koneelle eikä kirjanpitoon.
Token ei siis siirry pilveen. Oma build käyttää samaa sovellusnimeä kuin virallinen Kitsas, jotta
pilvikirjautuminen ja muut asetukset ovat yhteiset. Virallinen versio ei lue `MCP/`-avaimia.

---

## 4. Muutokset alkuperäiseen koodiin

Kaikki uusi koodi on hakemistossa `kitsas/mcp/`. Olemassa olevaa koodia on muutettu vain muutamalla rivillä:

| Tiedosto | Muutos |
|---|---|
| `kitsas/kitsas.pro` | `include(mcp/mcp.pri)` ja OpenJPEG-polku ympäristömuuttujasta |
| `kitsas/kitupiikkiikkuna.cpp` | `McpPalvelin::instanssi()->paivitaAsetuksista()` |
| `kitsas/maaritys/maarityssivu.{h,cpp}` | asetussivu "MCP-yhteys" |

```
kitsas/mcp/
  mcp.pri
  mcppalvelin.{h,cpp}        # QTcpServer, HTTP, Bearer-token, JSON-RPC, tools/list & tools/call
  mcpkutsu.{h,cpp}           # KpKysely-kutsujen async-kääre + aikakatkaisu + McpKokoaja
  mcptyokalu.h               # rajapinta: nimi, kuvaus, skeema, oikeus, kirjoittaa, suorita()
  mcpapu.{h,cpp}             # eurot, päivät, tilikaudet, sivutus
  mcpasetukset.{h,cpp}       # MCP/-asetukset ja token
  mcpmaaritys.{h,cpp}        # asetussivu
  mcpvahvistusdialogi.{h,cpp}# yleinen vahvistusdialogi
  budjettimuutos.{h,cpp}     # budjetin yhdistys, validointi ja diff
  tositemuokkaus.{h,cpp}     # tositteen lataus–muokkaus–tallennus Tosite-luokalla
  tyokalut/
    kirjanpitotyokalut.cpp   # kirjanpito_tiedot, tilikaudet, tilit, kohdennukset
    saldotyokalut.cpp        # saldot, tilin_viennit
    tositetyokalut.cpp       # tositteet, tosite
    budjettityokalut.cpp     # budjetti, budjettivertailu, budjetti_pohja, budjetti_kirjoita
    eratyokalut.cpp          # tase_erat, eran_viennit
    tarkastustyokalut.cpp    # tarkasta_kirjanpito
    korjaustyokalut.cpp      # tosite_korjaa, korjaustosite_luo, erat_kohdista
    liitetyokalut.cpp        # liite
    tiliotetyokalut.cpp      # tiliote
    lisaystyokalut.cpp       # tosite_lisaa, tiliote_kohdista
    projektityokalut.cpp     # projekti, kohdennus_luo, kohdenna
  testit/mcp_savutesti.py
```

---

## 5. Build

Kehitysbuild käännetään Windowsissa: Qt 6.12 (MSVC 2022 64-bit), Visual Studio 2026 ja `kaanna-msvc.bat`.
OpenJPEG haetaan valmiina binäärinä (`OPENJPEG_DIR` tai `../deps/`). Upstreamin MXE-ristikäännöstä ei käytetä.

---

## 6. Tila

| Vaihe | Sisältö | Tila |
|---|---|---|
| 0 | Build-ympäristö, muuttamaton Kitsas kääntyy | valmis |
| 1–3 | Palvelin, lukutyökalut, asetussivu | valmis, testattu pilvikirjanpidolla |
| 4–5 | Budjettityökalut ja vahvistusdialogi | valmis, tallennus testattu pilvessä |
| 7 | Tase-erien selvittely, tarkastus, korjaustyökalut | valmis, tallennukset testattu pilvessä (`tosite_korjaa`, `korjaustosite_luo`, `erat_kohdista`) |
| 8 | Liitteet, tiliote, tositteiden lisäys, projektit | valmis; `liite`, `tiliote`, `projekti` ja `tosite_lisaa` testattu pilvessä, `tiliote_kohdista`, `kohdennus_luo` ja `kohdenna` testaamatta |
| 6 | CI-julkaisu (`.exe`-artefakti), README | myöhemmin |

---

## 7. Tunnetut asiat ja avoimet kysymykset

1. **Budjetin etumerkit:** tulot ovat positiivisia ja menot negatiivisia, kuten saldoissa. Tämä on varmistettu koodista.
2. **Upstream-bugi:** SQLiten `SaldotRoute` palauttaa `/saldot?tili=N` väärin tulostileille.
   `tilin_viennit` kiertää tämän tuloslaskelmakyselyllä.
3. **Paikallinen tietokanta:** testattu toistaiseksi vain pilvikirjanpidolla.
4. **Tilikauden luonti:** tarvitaanko työkalu tulevan tilikauden luomiseen?
5. **Vientien päivämäärä:** `tosite_korjaa` ei muuta yksittäisen viennin päivää (vain koko tositteen).
6. **Asiakkaan aikakatkaisu:** jos vahvistus on pysäytetty pitkäksi aikaa, MCP-asiakas voi aikakatkaista
   pyynnön ennen kuin käyttäjä hyväksyy. Tallennus tehdään silti, joten lopputulos pitää tarkistaa ennen uusintayritystä.
