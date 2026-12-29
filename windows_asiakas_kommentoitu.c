/* ====================================================================
 * Windows-asiakas Raspberry Pi -palvelimelle (non-blocking)
 *
 * Ohjelma ottaa TCP-yhteyden Raspberry Pi:llä pyörivään tilakoneeseen,
 * lähettää sille käyttäjän kirjoittamia komentoja (KAYNNISTYS, SAMMUTUS)
 * ja näyttää Pi:n lähettämät JSON-viestit sitä mukaa kun ne saapuvat.
 *
 * Ohjelma ei jää odottamaan käyttäjän syötettä eikä verkkoa: sekä
 * näppäimistöä että socketia tarkistetaan vuorotellen silmukassa,
 * joten Pi:n viestit näkyvät vaikka käyttäjä ei kirjoittaisi mitään.
 *
 * Käännös (MinGW): gcc windows_asiakas.c -o windows_asiakas -lws2_32
 * Käännös (MSVC):  cl windows_asiakas.c   (pragma linkittää ws2_32.lib)
 * ==================================================================== */


/* --------------------------------------------------------------------
 * KIRJASTOT
 * -------------------------------------------------------------------- */

#include <winsock2.h>   // Windowsin socket-rajapinta: socket, connect, send, recv,
                        // ioctlsocket, closesocket, WSAStartup, WSACleanup, SOCKET
#include <ws2tcpip.h>   // Lisäfunktiot Winsockiin, tässä inet_pton (IP-osoite tekstistä binääriksi)
                        // Huom: winsock2.h pitää olla ennen windows.h:ta, jos se otetaan mukaan
#include <conio.h>      // Konsolin näppäimistöfunktiot: _kbhit (onko näppäin painettu)
                        // ja _getch (lue yksi merkki ilman Enteriä ja ilman kaikua)
#include <stdio.h>      // printf, scanf, snprintf, putchar, fflush
#include <string.h>     // strlen, strcmp, strncmp, strstr, strchr, memchr, memmove
#include <stdlib.h>     // strtol (merkkijono -> kokonaisluku)
#include <stdbool.h>    // bool, true, false

#pragma comment(lib, "ws2_32.lib")  // Käskee MSVC:n linkittämään Winsock-kirjaston automaattisesti.
                                    // GCC (MinGW) ei tunne tätä, siellä tarvitaan -lws2_32.


/* --------------------------------------------------------------------
 * VAKIOT
 * -------------------------------------------------------------------- */

#define PORT 8080            // TCP-portti, jota Pi:n palvelin kuuntelee (sama kuin Pi:n ohjelmassa)
#define KOMENTO_MAX 31       // Käyttäjän kirjoittaman komennon enimmäispituus merkkeinä
                             // (puskuri on yhden merkin suurempi loppunollaa varten)
#define VASTAANOTTO_MAX 512  // Pi:ltä tulevan datan vastaanottopuskurin koko tavuina


/* --------------------------------------------------------------------
 * TIETOTYYPIT
 * -------------------------------------------------------------------- */

// Yhden Pi:ltä saapuneen JSON-viestin purettu sisältö.
// Viestin muoto on {"id": <numero>, "status": <0/1>, "value": <numero>}
typedef struct {
    int status;   // Tilatieto: 1 = totta/onnistui, 0 = epätosi/epäonnistui
    int value;    // Mitattu tai asetettu arvo (esim. prosentti tai pinnin tila 0/1)
    int id;       // Mitä viesti koskee: yleensä GPIO-pinnin numero (esim. 17, 22, 23, 27)
} ViestiData;


/* --------------------------------------------------------------------
 * FUNKTIOIDEN ESITTELYT
 * Esittelyt kertovat kääntäjälle funktioiden tyypit ennen niiden määrittelyä.
 * -------------------------------------------------------------------- */

void tulosta_json_viesti(const char *json_viesti);
bool hae_int(const char *json, const char *avain, int *tulos);
bool hae_bool(const char *json, const char *avain, bool *tulos);


/* ====================================================================
 * tulosta_json_viesti
 *
 * Kuvaus:
 *   Tulostaa yhden Pi:ltä saapuneen JSON-viestin ja purkaa sen kentät
 *   (id, value, status). Lopuksi tulostaa ihmisen luettavan selityksen
 *   sen mukaan, minkä pinnin tai mittauksen viesti koskee.
 *
 * Argumentit:
 *   json_viesti - yksi JSON-viesti nullilla päätettynä merkkijonona,
 *                 ilman rivinvaihtoa lopussa. Funktio ei muuta sitä.
 *
 * Palauttaa:
 *   Ei mitään (void). Tulos näkyy konsolissa.
 *
 * Huomioita:
 *   - Jos jokin kentistä puuttuu, tulostetaan virheilmoitus, ja
 *     ViestiData säilyttää alkuarvonsa 0.
 *   - status luetaan kokonaislukuna (hae_int), joten palvelimen pitää
 *     lähettää se numerona (0 tai 1), ei sanoina true/false.
 * ==================================================================== */
void tulosta_json_viesti(const char *json_viesti) {
    // Tulostetaan ensin alkuperäinen viesti sellaisenaan
    printf("%s\n", json_viesti);

    // Purettu data alustetaan nollilla, jotta puuttuvat kentät eivät sisällä roskaa
    ViestiData data = {0};

    // Haetaan jokainen kenttä erikseen. Jokainen palauttaa true, jos kenttä löytyi.
    bool ok_id = hae_int(json_viesti, "id", &data.id);
    bool ok_value = hae_int(json_viesti, "value", &data.value);
    bool ok_status = hae_int(json_viesti, "status", &data.status);

    // Kaikkien kolmen kentän pitää onnistua, jotta viesti on kelvollinen
    if (ok_id && ok_value && ok_status) {
        printf("Purku onnistui!\n");
        printf("ID: %d\n", data.id);
        printf("Status: %s\n", data.status ? "true" : "false");
        printf("Value: %d\n", data.value);
    } else {
        printf("Virhe JSON-viestin purkamisessa.\n");
    }

    // Tulkitaan viestin id ja tulostetaan selitys.
    // Numerot vastaavat Pi:n GPIO-pinnejä:
    //   17, 22, 23, 27 = ulostulopinnit (tilat ja syötöt)
    //   18 = potentiometri 1 (akun tila), 5 = potentiometri 2 (polttoaineen määrä)
    switch (data.id) {
    case 17:    // pinni 17: odotustila, virrat päällä
        printf("odotustilassa ja virrat paalla\n");
        break;
    case 18:    // potentiometri 1: akun lataus prosentteina
        printf("akun tila on %d %%\n", data.value);
        break;
    case 22:    // pinni 22: polttoaineen syöttö (1 = päällä, 0 = pois)
        if (data.value==1){
            printf("polttoaineen syotto on paalla\n");}
        else{
            printf("polttoaineen syotto ei ole  paalla\n");}
        break;
    case 23:    // pinni 23: virran syöttö (1 = päällä, 0 = pois)
        if (data.value==1){
            printf("virran syotto on paalla\n");}
        else{
            printf("virran syotto ei ole  paalla\n");}
        break;
    case 27:    // pinni 27: käynnissä-tila
        printf("kaynnissatilassa\n");
        break;
    case 5:     // potentiometri 2: polttoaineen määrä prosentteina
        printf("polttoaineen maara on  %d %%\n", data.value);
        break;
    }
}


/* ====================================================================
 * hae_int
 *
 * Kuvaus:
 *   Etsii JSON-merkkijonosta annetun avaimen ja lukee sen perässä
 *   olevan kokonaisluvun. Esimerkiksi avaimella "id" merkkijonosta
 *   {"id": 17, "value": 1} löytyy luku 17.
 *   Tämä on yksinkertainen apufunktio, ei täysi JSON-jäsennin.
 *
 * Argumentit:
 *   json  - JSON-teksti nullilla päätettynä merkkijonona (ei muuteta)
 *   avain - etsittävä avain ilman lainausmerkkejä, esim. "id"
 *   tulos - osoitin muuttujaan, johon luettu luku tallennetaan
 *
 * Palauttaa:
 *   true  - avain ja sen perässä oleva luku löytyi
 *   false - avainta tai lukua ei löytynyt
 *
 * Huomioita:
 *   - Luotettava arvo on *tulos vain, kun palautus on true.
 *   - Funktio löytää avaimen ensimmäisen esiintymän tekstistä.
 * ==================================================================== */
bool hae_int(const char *json, const char *avain, int *tulos) {
    // Rakennetaan hakusana lainausmerkkeineen: id -> "id"
    char hakusana[64];
    snprintf(hakusana, sizeof(hakusana), "\"%s\"", avain);

    // Etsitään avain merkkijonosta
    const char *pos = strstr(json, hakusana);
    if (!pos) return false;

    // Siirrytään avaimen jälkeiseen kaksoispisteeseen
    pos = strchr(pos + strlen(hakusana), ':');
    if (!pos) return false;
    pos++; // Ohitetaan ':'

    // strtol ohittaa automaattisesti välilyönnit ennen numeroa
    char *loppu;   // osoittaa ensimmäiseen merkkiin, jota strtol ei enää tulkinnut luvuksi
    *tulos = (int)strtol(pos, &loppu, 10);

    return (pos != loppu); // Palauttaa true, jos luku löytyi
}


/* ====================================================================
 * hae_bool
 *
 * Kuvaus:
 *   Etsii JSON-merkkijonosta annetun avaimen ja lukee sen perässä
 *   olevan totuusarvon (true tai false sanoina).
 *   Huom: ohjelma ei tällä hetkellä käytä tätä funktiota, koska
 *   status luetaan numerona. Se on valmiina, jos viestimuoto muuttuu.
 *
 * Argumentit:
 *   json  - JSON-teksti nullilla päätettynä merkkijonona (ei muuteta)
 *   avain - etsittävä avain ilman lainausmerkkejä
 *   tulos - osoitin muuttujaan, johon totuusarvo tallennetaan
 *
 * Palauttaa:
 *   true  - avain löytyi ja sen perässä oli true tai false
 *   false - avainta ei löytynyt tai arvo ei ollut true/false
 * ==================================================================== */
bool hae_bool(const char *json, const char *avain, bool *tulos) {
    // Rakennetaan hakusana lainausmerkkeineen
    char hakusana[64];
    snprintf(hakusana, sizeof(hakusana), "\"%s\"", avain);

    // Etsitään avain ja siirrytään sen jälkeiseen kaksoispisteeseen
    const char *pos = strstr(json, hakusana);
    if (!pos) return false;

    pos = strchr(pos + strlen(hakusana), ':');
    if (!pos) return false;
    pos++;

    // Ohitetaan mahdolliset välilyönnit ja rivinvaihdot
    while (*pos == ' ' || *pos == '\t' || *pos == '\n' || *pos == '\r') {
        pos++;
    }

    // Verrataan alkua sanoihin true ja false
    if (strncmp(pos, "true", 4) == 0) {
        *tulos = true;
        return true;
    } else if (strncmp(pos, "false", 5) == 0) {
        *tulos = false;
        return true;
    }

    return false;
}


/* ====================================================================
 * piirra_kehote
 *
 * Kuvaus:
 *   Tyhjentää konsolin nykyisen rivin ja kirjoittaa sen uudelleen
 *   kehotteena "> " sekä käyttäjän tähän mennessä kirjoittama komento.
 *   Tarvitaan, koska Pi:n viesti voi saapua kesken kirjoittamisen,
 *   jolloin viesti tulostetaan ja kirjoitettu teksti palautetaan
 *   näkyviin sen perään.
 *
 * Argumentit:
 *   komento - tähän mennessä kirjoitettu komento nullilla päätettynä
 *             merkkijonona (voi olla tyhjä)
 *
 * Palauttaa:
 *   Ei mitään (void).
 * ==================================================================== */
static void piirra_kehote(const char *komento) {
    // \r siirtää kursorin rivin alkuun, 60 välilyöntiä peittää vanhan sisällön,
    // toinen \r palaa alkuun ja sen jälkeen piirretään kehote ja komento
    printf("\r%*s\r> %s", 60, "", komento);
    fflush(stdout);   // pakotetaan tuloste näkyviin heti (rivinvaihtoa ei ole)
}


/* ====================================================================
 * main
 *
 * Kuvaus:
 *   Ohjelman pääfunktio. Alustaa Winsockin, kysyy Pi:n IP-osoitteen,
 *   ottaa yhteyden palvelimeen ja ajaa sen jälkeen silmukkaa, joka
 *   vuorotellen (1) lukee näppäimistöä, (2) lukee verkkoa ja
 *   (3) odottaa hetken. Kumpikaan luku ei jää odottamaan.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   0 - ohjelma päättyi normaalisti (EXIT tai yhteyden katkeaminen)
 *   1 - alustus tai yhteyden muodostus epäonnistui
 * ==================================================================== */
int main(void) {

    /* ---------- Vaihe 1: Winsockin alustus ---------- */

    WSADATA wsa;   // täyttyy tiedoilla käytetystä Winsock-toteutuksesta
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {   // pyydetään versiota 2.2
        printf("WSAStartup epaonnistui.\n");
        return 1;
    }

    /* ---------- Vaihe 2: Pi:n osoite käyttäjältä ---------- */

    char ip[64];   // Pi:n IP-osoite tekstinä, esim. "192.168.1.50"
    printf("Enter Raspberry Pi IP address: ");
    if (scanf("%63s", ip) != 1) {   // luetaan enintään 63 merkkiä
        WSACleanup();
        return 1;
    }

    /* ---------- Vaihe 3: socketin luonti ja yhteyden muodostus ---------- */

    SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);   // TCP-socket (IPv4)
    if (sock == INVALID_SOCKET) {
        printf("Socketin luonti epaonnistui.\n");
        WSACleanup();
        return 1;
    }

    // Palvelimen osoite: IPv4 ja portti. IP-osoite täytetään seuraavalla rivillä.
    struct sockaddr_in server = { .sin_family = AF_INET, .sin_port = htons(PORT) };
    inet_pton(AF_INET, ip, &server.sin_addr);   // muuntaa tekstin binääriosoitteeksi

    // Yhteys otetaan blokkaavasti, ja vasta onnistumisen jälkeen socket
    // vaihdetaan non-blocking-tilaan.
    if (connect(sock, (struct sockaddr *)&server, sizeof(server)) == SOCKET_ERROR) {
        printf("Connection failed.\n");
        closesocket(sock);
        WSACleanup();
        return 1;
    }

    // Non-blocking-tila: recv palaa heti, vaikka dataa ei olisi saatavilla.
    // Arvo 1 = päälle, 0 = pois.
    u_long ei_blokkaava = 1;
    if (ioctlsocket(sock, FIONBIO, &ei_blokkaava) == SOCKET_ERROR) {
        printf("Non-blocking-tilan asetus epaonnistui.\n");
        closesocket(sock);
        WSACleanup();
        return 1;
    }

    /* ---------- Vaihe 4: silmukan muuttujat ---------- */

    // Näppäimistöltä kerätty komento (rivi rakennetaan merkki kerrallaan)
    char komento[KOMENTO_MAX + 1] = {0};   // komennon teksti (+1 loppunollalle)
    int komento_pituus = 0;                // montako merkkiä komennossa on tällä hetkellä

    // Pi:ltä tulleet tavut kerätään tänne, kunnes kokonainen rivi on saatu
    char vastaanotto[VASTAANOTTO_MAX];     // vastaanottopuskuri (voi sisältää keskeneräisen viestin)
    int vastaanotto_pituus = 0;            // montako tavua puskurissa on tällä hetkellä

    bool lopeta = false;                   // asetetaan true, kun ohjelma halutaan lopettaa

    printf("Connected! Komennot: KAYNNISTYS, SAMMUTUS tai EXIT\n");
    piirra_kehote(komento);

    /* ---------- Vaihe 5: pääsilmukka ---------- */

    while (!lopeta) {

        /* --- 5.1 Näppäimistö: luetaan vain, jos jokin näppäin on painettu --- */
        while (_kbhit()) {                 // _kbhit palaa heti: nollasta poikkeava, jos näppäin odottaa
            int ch = _getch();             // luetaan painettu merkki ilman Enteriä

            if (ch == '\r' || ch == '\n') {
                // Enter: komento on valmis
                printf("\n");
                if (komento_pituus > 0) {
                    if (strcmp(komento, "EXIT") == 0) {
                        // EXIT lopettaa ohjelman, sitä ei lähetetä Pi:lle
                        lopeta = true;
                    } else if (send(sock, komento, (int)strlen(komento), 0) == SOCKET_ERROR) {
                        // Komento lähetetään Pi:lle. Virhe lopettaa ohjelman.
                        printf("Lahetys epaonnistui (virhe %d).\n", WSAGetLastError());
                        lopeta = true;
                    }
                }
                // Tyhjennetään komento seuraavaa kirjoitusta varten
                komento[0] = '\0';
                komento_pituus = 0;
                if (lopeta) break;
                piirra_kehote(komento);
            }
            else if (ch == 8) {                         // Backspace
                // Poistetaan viimeinen merkki ja piirretään rivi uudelleen
                if (komento_pituus > 0) {
                    komento[--komento_pituus] = '\0';
                    piirra_kehote(komento);
                }
            }
            else if (ch == 0 || ch == 224) {            // nuolinäppäimet yms.
                // Erikoisnäppäimet tuottavat kaksi tavua. Ohitetaan toinen tavu.
                (void)_getch();
            }
            else if (ch >= 32 && ch < 127 && komento_pituus < KOMENTO_MAX) {
                // Tavallinen tulostettava merkki: lisätään komennon loppuun ja näytetään ruudulla
                komento[komento_pituus++] = (char)ch;
                komento[komento_pituus] = '\0';
                putchar(ch);
                fflush(stdout);
            }
        }
        if (lopeta) break;

        /* --- 5.2 Verkko: recv palaa heti, vaikka dataa ei olisi --- */

        // Montako tavua puskuriin mahtuu (yksi paikka jätetään varalle)
        int tilaa = VASTAANOTTO_MAX - vastaanotto_pituus - 1;
        if (tilaa <= 0) {
            // puskuri täynnä ilman rivinvaihtoa: hylätään vanha sisältö
            vastaanotto_pituus = 0;
            tilaa = VASTAANOTTO_MAX - 1;
        }

        // Luetaan kaikki, mitä on saatavilla (enintään tilaa-verran), puskurin loppuun
        int bytes = recv(sock, vastaanotto + vastaanotto_pituus, tilaa, 0);

        if (bytes > 0) {
            // Dataa saapui: kasvatetaan puskurin pituutta
            vastaanotto_pituus += bytes;

            // TCP on tavuvirta. Yksi recv voi sisältää useita viestejä tai vain osan viestistä.
            // Siksi käsitellään kaikki kokonaiset rivit (palvelin päättää JSONin '\n'-merkkiin).
            char *rivin_alku = vastaanotto;   // käsiteltävän rivin alku
            char *rivin_loppu;                // löytynyt rivinvaihto-merkki
            while ((rivin_loppu = memchr(rivin_alku, '\n',
                        vastaanotto + vastaanotto_pituus - rivin_alku)) != NULL) {
                *rivin_loppu = '\0';          // päätetään rivi nollalla, jolloin siitä tulee merkkijono
                if (*rivin_alku != '\0') {    // ohitetaan tyhjät rivit
                    printf("\r%*s\r", 60, "");          // tyhjennetään kehoterivi
                    tulosta_json_viesti(rivin_alku);    // puretaan ja näytetään viesti
                    piirra_kehote(komento);             // palautetaan kehote ja kirjoitettu teksti
                }
                rivin_alku = rivin_loppu + 1;           // siirrytään seuraavan rivin alkuun
            }

            // Keskeneräinen rivi siirretään puskurin alkuun odottamaan loppuaan
            int jaljella = (int)(vastaanotto + vastaanotto_pituus - rivin_alku);   // käsittelemättömät tavut
            memmove(vastaanotto, rivin_alku, jaljella);
            vastaanotto_pituus = jaljella;
        }
        else if (bytes == 0) {
            // Palvelin sulki yhteyden kohteliaasti
            printf("\nDisconnected from Raspberry Pi.\n");
            break;
        }
        else {
            // bytes < 0: joko ei dataa juuri nyt (normaali tilanne) tai oikea virhe
            int virhe = WSAGetLastError();    // Winsockin virhekoodi
            if (virhe != WSAEWOULDBLOCK) {
                printf("\nrecv epaonnistui (virhe %d).\n", virhe);
                break;
            }
            // WSAEWOULDBLOCK: dataa ei ole juuri nyt, jatketaan silmukkaa
        }

        /* --- 5.3 Lyhyt tauko, ettei silmukka käytä koko suoritinta --- */
        Sleep(10);   // 10 millisekuntia
    }

    /* ---------- Vaihe 6: siivous ---------- */

    closesocket(sock);   // suljetaan yhteys
    WSACleanup();        // vapautetaan Winsock
    return 0;
}
