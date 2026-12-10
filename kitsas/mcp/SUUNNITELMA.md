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

### Kirjoitustyökalut (vain budjetti)

| Työkalu | Parametrit | Toiminta |
|---|---|---|
| `budjetti_kirjoita` | `tilikausi`, `rivit: [{tili, kohdennus=0, euro}]`, `tila=yhdista\|korvaa`, `kuivaharjoitus=true` | Lukee nykyisen budjetin, yhdistää muutokset ja palauttaa muutoslistan. Tallentaa `PUT /budjetti/{alkaa}` vasta, kun `kuivaharjoitus=false`. |
| `budjetti_pohja` | `lahde=budjetti\|toteuma`, `lahde_tilikausi`, `kohde_tilikausi`, `kerroin=1.0`, `pyoristys=0` | Muodostaa ehdotuksen (aina kuivaharjoitus). Tallennus tehdään `budjetti_kirjoita`-työkalulla. |

Kirjoituksen turvamekanismit:

1. **Vahvistus Kitsaksessa:** ennen tallennusta Kitsas näyttää dialogin, jossa on muutoslista
   (tili, kohdennus, vanha → uusi, kokonaissummat). Tallennus tehdään vain, jos käyttäjä hyväksyy.
   Asetuksella vahvistuksen voi ohittaa, mutta oletuksena se on päällä.
2. Tilikausi on olemassa ja alkaa `kp()->tilitpaatetty()`-päivän jälkeen. Oletuksena sallitaan
   vain käynnissä olevat ja tulevat kaudet.
3. Tilit ovat olemassa ja ovat tulostilejä (`Tili::onko(TiliLaji::TULOS)`), ja kohdennukset ovat olemassa.
4. Koska `PUT /budjetti` korvaa koko kauden budjetin, tallennettava data on aina
   *nykyinen + muutokset* (paitsi `tila=korvaa`). Vanha budjetti tallennetaan varmuuskopioksi
   JSON-tiedostona (`QStandardPaths::AppDataLocation/mcp-budjetit/…`), ja tallennuksen jälkeen
   budjetti luetaan takaisin ja tarkistetaan.
5. Kirjoitusoikeus kytketään asetuksista erikseen päälle tai pois.
6. Kirjoitus kirjataan lokiin (aika, kirjanpito, tilikausi, muutettujen rivien määrä).

Uuden tilikauden luonti ei kuulu ensimmäiseen versioon. Jos kohdekautta ei ole, työkalu ohjeistaa
luomaan sen Kitsaksessa (Asetukset → Tilikaudet).

---

## 3. Käyttöliittymä

- **Asetussivu "MCP-yhteys"** (`maaritys/`): ota käyttöön, portti (oletus 7387), token
  (näytä, kopioi, uusi), salli budjetin kirjoitus, vaadi vahvistus. Lisäksi valmiit
  konfiguraatiopätkät Claude Codelle ja Claude Desktopille kopioitavaksi.
- **Tilarivin ilmaisin:** MCP päällä / pyyntö käynnissä / viimeisin työkalu.
- **Vahvistusdialogi** budjetin kirjoitukselle (ks. edellä).

Asetukset tallennetaan `kp()->settings()`:iin eli koneelle, ei kirjanpitoon. Token ei siis siirry pilveen.

---

## 4. Muutokset koodiin (upstream-yhteensopivuus)

Kaikki uusi koodi menee hakemistoon `kitsas/mcp/`. Olemassa olevaan koodiin koskettavat kohdat
pidetään minimissä, jotta upstreamin päivitykset saadaan mergettyä helposti:

| Tiedosto | Muutos |
|---|---|
| `kitsas/sources.pri` (tai `kitsas.pri`) | `include(mcp/mcp.pri)` |
| `kitsas/kitupiikkiikkuna.cpp` | MCP-palvelimen käynnistys + tilarivin ilmaisin (muutama rivi) |
| `kitsas/maaritys/` | asetussivun rekisteröinti listaan (1–2 riviä) |
| `kitsas/versio.h` / `main.cpp` | sovelluksen nimi/versio-tunniste "Kitsas MCP" (eri asetusavaimet kuin virallisella) |

```
kitsas/mcp/
  mcp.pri
  mcppalvelin.{h,cpp}        # QTcpServer, HTTP-jäsennin, autentikointi
  mcpjsonrpc.{h,cpp}         # initialize, tools/list, tools/call, ping, virheet
  mcptehtava.{h,cpp}         # asynkronisten KpKysely-kutsujen kokoaja + aikakatkaisu
  mcptyokalu.h               # rajapinta: nimi, kuvaus, inputSchema, oikeus, suorita()
  tyokalut/
    kirjanpitotyokalut.cpp   # kirjanpito_tiedot, tilikaudet, tilit, kohdennukset
    saldotyokalut.cpp        # saldot, tilin_viennit
    tositetyokalut.cpp       # tositteet, tosite
    budjettityokalut.cpp     # budjetti, budjettivertailu, budjetti_pohja, budjetti_kirjoita
  budjettimuutos.{h,cpp}     # yhdistys, validointi ja diff (puhdas logiikka, testattava)
  mcpvahvistusdialogi.{h,cpp,ui}
  mcpmaaritys.{h,cpp,ui}     # asetussivu
unittest/mcp/                # Qt Test: JSON-RPC, HTTP-jäsennin, budjettimuutos
```

---

## 5. Build

Upstreamin Windows-build käännetään ristiin Linuxissa MXE:llä (`kaanna-qt6.sh`), ja tällä
koneella ei ole Qt:ta. Vaihtoehdot:

| Vaihtoehto | Plussat | Miinukset |
|---|---|---|
| **A. GitHub Actions forkissa** (Ubuntu + MXE tai Windows + aqtinstall/MSVC) | toistettava, `.exe` artefaktina jokaisesta pushista | ensimmäinen pystytys työläs (WebEngine, Pdf) |
| B. Qt 6 + Qt Creator paikallisesti Windowsiin | nopea kehityssykli ja debuggaus | iso asennus (WebEngine vaatii MSVC:n) |
| C. WSL + MXE kuten upstream | sama ympäristö kuin tekijällä | MXE:n käännös kestää tunteja |

**Suositus:** B kehitykseen ja A julkaisuihin. Vaihe 0 on, että **muuttamaton** Kitsas kääntyy ja
käynnistyy, ennen kuin MCP-koodia kirjoitetaan.

---

## 6. Toteutusvaiheet

| Vaihe | Sisältö | Valmis kun |
|---|---|---|
| 0 | Build-ympäristö (B) + CI-runko (A), muuttamaton Kitsas kääntyy | `kitsas.exe` käynnistyy ja avaa pilvikirjanpidon |
| 1 | `McpPalvelin` + JSON-RPC + `kirjanpito_tiedot` | Claude Code yhdistää ja näkee auki olevan kirjanpidon nimen |
| 2 | Lukutyökalut (tilit, saldot, viennit, tositteet, budjetti) | toimivat sekä pilvi- että paikallisella kirjanpidolla |
| 3 | Asetussivu, token, tilarivi | MCP:n saa päälle ja pois UI:sta |
| 4 | `budjettimuutos` + yksikkötestit, `budjetti_kirjoita` + vahvistusdialogi + varmuuskopio | kuivaharjoitus ja kirjoitus testattu molemmissa tallennustavoissa |
| 5 | `budjettivertailu`, `budjetti_pohja` | luvut täsmäävät Kitsaksen budjettivertailuraporttiin |
| 6 | CI-julkaisu (`.exe`-artefakti), README | asennettava build forkin Releases-sivulla |

Vaiheen 2 työkaluryhmät (kirjanpito/tilit, saldot/viennit, tositteet, budjetti) ovat toisistaan
riippumattomia, kun vaiheen 1 `McpTyokalu`-rajapinta on valmis. Ne voidaan siis tehdä rinnakkain.

---

## 7. Avoimet kysymykset

1. **Build-ympäristö:** asennetaanko Qt 6 (MSVC) tälle koneelle (vaihtoehto B)?
2. **Tilikauden luonti:** tarvitaanko työkalu tulevan tilikauden luomiseen, vai luodaanko kausi
   aina käsin?
3. **Budjetin etumerkit:** ovatko sekä tulot että menot budjetissa positiivisia? Tarkistetaan
   `arkisto/budjettimodel.cpp`:stä ja oikeasta datasta ennen vaihetta 4.
4. **Vahvistusdialogi:** riittääkö yksi dialogi per kirjoitus, vai halutaanko myös asetus
   "salli ilman vahvistusta tämän istunnon ajan"?
5. **Liitteet:** halutaanko myöhemmin tositteen liitteiden (PDF/kuva) luku MCP:n kautta?
