/* ====================================================================
 * Raspberry Pi -tilakone
 *
 * Ohjelma pyörittää tilakonetta, joka simuloi agregaatin (generaattorin)
 * ohjausta GPIO-pinneillä. Tiloja on neljä: ODOTUS, KAYNNISTYS, KAYNNISSA
 * ja SAMMUTUS.
 *
 *  - Kaksi potentiometriä simuloi akun varaustasoa ja polttoaineen määrää.
 *  - Ulostulopinnit (esim. LEDit) kuvaavat tiloja, polttoaineen ja virran
 *    syöttöä sekä käynnistys- ja sammutuspainikkeita.
 *  - Ohjelma toimii TCP-palvelimena (portti 8080). Windows-asiakas
 *    lähettää komennot KAYNNISTYS ja SAMMUTUS, ja Pi lähettää
 *    mittaukset ja tilatiedot asiakkaalle JSON-viesteinä.
 *
 * Pääsilmukka pyörii sekunnin välein ja on non-blocking: se ei jää
 * odottamaan asiakasta eikä komentoja.
 *
 * Käännös: gcc -Wall -Wextra pi_tilakone.c -o pi_tilakone -lgpiod
 * ==================================================================== */


/* --------------------------------------------------------------------
 * KIRJASTOT
 * -------------------------------------------------------------------- */

#include <stdio.h>      // printf, fprintf, perror, snprintf
#include <gpiod.h>      // libgpiod (versio 2): GPIO-pinnien ohjaus ja luku
#include <stdbool.h>    // bool, true, false
#include <stdlib.h>     // EXIT_FAILURE
#include <string.h>     // memset, strlen, strncmp
#include <unistd.h>     // read, close, sleep, usleep (POSIX)
#include <arpa/inet.h>  // verkko-ohjelmointi: sockaddr_in, htons, INADDR_ANY
                        // (Linuxissa tuo mukanaan myös socket-funktioiden määrittelyt)
#include <fcntl.h>      // fcntl, O_NONBLOCK: socketin vaihto non-blocking-tilaan
#include <errno.h>      // errno, EAGAIN, EWOULDBLOCK: virhekoodit
#include <signal.h>     // signal, SIGINT, sig_atomic_t: Ctrl+C:n käsittely


/* --------------------------------------------------------------------
 * VAKIOT
 * -------------------------------------------------------------------- */

#define CHIP_PATH "/dev/gpiochip0"   // GPIO-ohjaimen laitetiedosto Raspberry Pi:llä

// GPIO-pinnien numerot (BCM-numerointi)
#define LINE_OFFSET_17 17   // ulostulo: odotustila ja virrat päällä
#define LINE_OFFSET_27 27   // ulostulo: käynnissä-tila
#define LINE_OFFSET_22 22   // ulostulo: polttoaineen syöttö
#define LINE_OFFSET_23 23   // ulostulo: virran syöttö
#define LINE_OFFSET_25 25   // ulostulo: käynnistys (startti)
#define LINE_OFFSET_26 26   // ulostulo: polttoaineen syötön sammutuspainike
#define PORT 8080           // TCP-portti, jota palvelin kuuntelee

// Ensimmäisen potentiometrin pinnit (akun tila)
#define POT1_PIN_A 18       // lataus/purkupinni A
#define POT1_PIN_B 24       // lataus/purkupinni B (tämän tila luetaan)

// Toisen potentiometrin pinnit (polttoaineen määrä, ei käytä pinnejä 17, 18, 22, 23, 24, 27)
#define POT2_PIN_A 5        // lataus/purkupinni A
#define POT2_PIN_B 6        // lataus/purkupinni B (tämän tila luetaan)

// Skaalauksen minimi- ja maksimivakiot (säädä kalibroinnin mukaan)
// Arvot ovat mittauksen kierroslaskurin lukemia: min vastaa 0 %:a ja max 100 %:a.
#define POT1_MIN_ARVO 2500UL
#define POT1_MAX_ARVO 100000UL

#define POT2_MIN_ARVO 50UL
#define POT2_MAX_ARVO 5400UL

// Aikakatkaisun maksimikierrosmäärä (estää ikuisen silmukan vikatilanteessa)
#define POT_AIKAKATKAISU_MAX 500000UL

// Sekunnin viive Windows ja POSIX järjestelmissä
// Raspberry Pi:llä (Linux) käytetään sleep(1). Windows-haara on mukana vain
// siirrettävyyden vuoksi, koska libgpiod toimii vain Linuxissa.
#ifdef _WIN32
    #include <windows.h>
    #define ODOTA_SEKUNTI() Sleep(1000)
#else
    #include <unistd.h>    // jo mukana yllä, kaksoisincludea suojaa include guard
    #define ODOTA_SEKUNTI() sleep(1)
#endif


/* --------------------------------------------------------------------
 * KEHITYS: KEHYS KATKAISUN KÄSITTELYLLE
 * -------------------------------------------------------------------- */

// Lippu, jonka avulla pääsilmukka tietää milloin pitää lopettaa.
// volatile: arvo voi muuttua signaalinkäsittelijässä, joten kääntäjä ei saa
//           optimoida sen lukemista pois.
// sig_atomic_t: tyyppi, jonka luku ja kirjoitus on turvallista signaalin kanssa.
static volatile sig_atomic_t running = 1;


/* ====================================================================
 * handle_sigint
 *
 * Kuvaus:
 *   Signaalinkäsittelijä, joka kutsutaan, kun käyttäjä painaa Ctrl+C
 *   (SIGINT). Se asettaa lipun running nollaksi, jolloin pääsilmukka
 *   päättyy rauhallisesti ja resurssit ehditään vapauttaa.
 *
 * Argumentit:
 *   sig - signaalin numero (ei käytetä)
 *
 * Palauttaa:
 *   Ei mitään (void).
 * ==================================================================== */
static void handle_sigint(int sig) {
    (void)sig;       // estää varoituksen käyttämättömästä parametrista
    running = 0;     // pääsilmukan ehto while (running) muuttuu epätodeksi
}


/* --------------------------------------------------------------------
 * TIETOTYYPIT
 * -------------------------------------------------------------------- */

// Potentiometrin tiedot. Rakenne pitää määritellä ennen sitä käyttäviä
// funktioiden esittelyjä ja muuttujia.
struct Potentiometri {
    struct gpiod_chip *chip;               // avattu GPIO-ohjain
    struct gpiod_line_request *request;    // varattu pinnipari (A ja B), jota ohjataan
    struct gpiod_line_config *purku_cfg;   // asetus: A = tulo, B = ulostulo matala (purkuvaihe)
    struct gpiod_line_config *lataus_cfg;  // asetus: A = ulostulo korkea, B = tulo (latausvaihe)
    unsigned int pin_a;                    // pinnin A numero
    unsigned int pin_b;                    // pinnin B numero (tämän tilaa luetaan mittauksessa)
    unsigned long min_arvo;                // raakalukema, jota vastaa 0 %
    unsigned long max_arvo;                // raakalukema, jota vastaa 100 %
};

// ohjelma pyorii tilakoneena, jossa on neljä tilaa.
typedef enum {
    TILA_ODOTUS,       // perustila: akkua tarkkaillaan, odotetaan käynnistyskomentoa
    TILA_KAYNNISTYS,   // käynnistyssekvenssi: tarkistukset ja syöttöjen avaus
    TILA_KAYNNISSA,    // normaali toiminta: polttoaineen ja virran seuranta
    TILA_SAMMUTUS      // sammutussekvenssi: syöttöjen katkaisu
} Tila;

// Määritellään tapahtumat (syötteet)
// Seuraavat tapahtumat ohjaavat tilakonetta.
// Ne ovat toimintoja, joita ohjelmassa tapahtuu.
typedef enum {
    TAPAHTUMA_ODOTUS_PYORII,     // pääsilmukka ajaa odotustilan normaalia kierrosta
    TAPAHTUMA_KAYNNISSA_PYORII,  // pääsilmukka ajaa käynnissä-tilan normaalia kierrosta
    TAPAHTUMA_SAMMUTUS,          // pääsilmukka ajaa sammutustilaa
    TAPAHTUMA_NULL               // dummy tapahtuma: ei erityistä tapahtumaa (esim. komennon jälkeen)
} Tapahtuma;


/* --------------------------------------------------------------------
 * GLOBAALIT MUUTTUJAT
 * -------------------------------------------------------------------- */

int client_fd = -1;                         // yhdistyneen Windows-asiakkaan socket, -1 = ei asiakasta
bool polttoaineen_syotto = false;           // polttoaineen syötön viimeksi luettu tila (pinni 22)
int akun_tila = 0;                          // akun varaus prosentteina (0-100), viimeisin mittaus
int polttoaineen_tila = 0;                  // polttoaineen määrä prosentteina (0-100), viimeisin mittaus
bool virran_syotto = false;                 // virran syötön viimeksi luettu tila (pinni 23)
Tila tilakone_status;                       // tilakoneen nykyinen tila
bool polttoaineen_syoton_sammuttaminen = false;  // varattu tulevaa käyttöä varten (ei käytössä)
struct Potentiometri pot1, pot2;            // pot1 = akku, pot2 = polttoaine
bool polttoaineensyotonluku_onnistui = false;    // varattu tulevaa käyttöä varten (ei käytössä)

// Ulostulopinnit varataan kerran ohjelman alussa ja pidetään varattuna
// koko ajon ajan. Jos pyyntö vapautetaan, pinni palaa oletustilaansa
// eikä kirjoitettu arvo säily.
static struct gpiod_line_request *ulostulot = NULL;   // pyyntö kaikille ulostulopinneille (NULL = ei varattu)

// Luettelo kaikista ulostulopinneistä. alusta_ulostulot varaa ne kerralla.
static const unsigned int ULOSTULO_PINNIT[] = {
    LINE_OFFSET_17, LINE_OFFSET_22, LINE_OFFSET_23, LINE_OFFSET_27, LINE_OFFSET_25, LINE_OFFSET_26
};

// Ulostulopinnien lukumäärä, lasketaan taulukon koosta
#define ULOSTULO_MAARA (sizeof(ULOSTULO_PINNIT) / sizeof(ULOSTULO_PINNIT[0]))


/* --------------------------------------------------------------------
 * FUNKTIOIDEN ESITTELYT
 * Esittelyt kertovat kääntäjälle funktioiden tyypit ennen niiden määrittelyä.
 * -------------------------------------------------------------------- */

Tila paivita_tilakone(Tila, Tapahtuma);
bool hae_akun_tila(void);
bool hae_polttoaine_maara(void);
int hae_polttoaineen_syotto(void);
int hae_virran_syotto(void);
int alusta_ulostulot(void);
void sammuta_polttoaineen_syotto(void);
void vapauta_ulostulot(void);
int kirjoita_gpio(unsigned int, int);
int lue_gpio(unsigned int);
int alusta_potentiometri(struct Potentiometri*,
                         unsigned int, unsigned int,
                         unsigned long, unsigned long,
                         const char*);
long lue_potentiometri(struct Potentiometri*);
int laske_prosentti(const struct Potentiometri*, long);
void vapauta_potentiometri(struct Potentiometri*);
void laheta_JSON(int, bool, int);

/*
Pinnien merkitykset:
pin 17 = odotustilassa ja virrat päällä
pin 22 = polttoaineen syotto on paalla
pin 23 = virran syotto on paalla
pin 27 = kaynnissatilassa
pin 26 = polttoaineen syoton sammutus
pin 25 = kaynnistys.
Pin 18 = akun tila.
pin 5 = polttoaineen määrä
*/


// ---------------------------------------------------------------
// Sensoritietojen haku
// ---------------------------------------------------------------

/* ====================================================================
 * hae_akun_tila
 *
 * Kuvaus:
 *   Mittaa akkua simuloivan potentiometrin (pot1), muuntaa lukeman
 *   prosentiksi ja tallentaa sen globaaliin muuttujaan akun_tila.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   true  - mittaus onnistui (akun_tila on 0-100)
 *   false - mittaus epäonnistui (aikakatkaisu tai virhe), akun_tila = -1
 * ==================================================================== */
bool hae_akun_tila(void) {
    akun_tila = laske_prosentti(&pot1, lue_potentiometri(&pot1));
    return akun_tila >= 0;
}

/* ====================================================================
 * hae_polttoaine_maara
 *
 * Kuvaus:
 *   Mittaa polttoainetta simuloivan potentiometrin (pot2), muuntaa
 *   lukeman prosentiksi ja tallentaa sen globaaliin muuttujaan
 *   polttoaineen_tila.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   true  - mittaus onnistui (polttoaineen_tila on 0-100)
 *   false - mittaus epäonnistui, polttoaineen_tila = -1
 * ==================================================================== */
bool hae_polttoaine_maara(void) {
    polttoaineen_tila = laske_prosentti(&pot2, lue_potentiometri(&pot2));
    return polttoaineen_tila >= 0;
}

/* ====================================================================
 * hae_polttoaineen_syotto
 *
 * Kuvaus:
 *   Lukee polttoaineen syötön pinnin (22) tilan ja tallentaa sen
 *   globaaliin muuttujaan polttoaineen_syotto.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   1  - syöttö on päällä
 *   0  - syöttö ei ole päällä
 *  -1  - pinnin luku epäonnistui
 * ==================================================================== */
int hae_polttoaineen_syotto(void) {
    int arvo = lue_gpio(LINE_OFFSET_22);
    if (arvo < 0) {
        return -1;                                  // lukuvirhe
    }
    return polttoaineen_syotto = (arvo == 1);       // tallennetaan ja palautetaan 0 tai 1

}

/* ====================================================================
 * hae_virran_syotto
 *
 * Kuvaus:
 *   Lukee virran syötön pinnin (23) tilan ja tallentaa sen
 *   globaaliin muuttujaan virran_syotto.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   1  - syöttö on päällä
 *   0  - syöttö ei ole päällä
 *  -1  - pinnin luku epäonnistui
 * ==================================================================== */
int hae_virran_syotto(void) {
    int arvo = lue_gpio(LINE_OFFSET_23);
        if (arvo < 0) {
        return -1;                                  // lukuvirhe
    }
    return virran_syotto = (arvo == 1);             // tallennetaan ja palautetaan 0 tai 1
}

/* ====================================================================
 * sammuta_polttoaineen_syotto
 *
 * Kuvaus:
 *   Tarkistaa, onko sammutuspainike (pinni 26) painettuna. Jos on,
 *   katkaisee polttoaineen syötön laskemalla pinnin 22 matalaksi.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   Ei mitään (void). Vaikutus näkyy pinnin 22 tilassa.
 * ==================================================================== */
void sammuta_polttoaineen_syotto(void) {
    //jos polttoaineen sammutuskytkin on laitettu päälle niin kirjoitetaan 22 pinni alas eli polttoaineen syotto katkaistaan
    if (lue_gpio(26)==1){
        kirjoita_gpio(22, 0);
    }
}

// ---------------------------------------------------------------
// GPIO-ulostulot
// ---------------------------------------------------------------

/* ====================================================================
 * alusta_ulostulot
 *
 * Kuvaus:
 *   Varaa kaikki ulostulopinnit (taulukko ULOSTULO_PINNIT) kerralla
 *   ulostuloiksi, alkuarvona matala (0). Pyyntö tallennetaan globaaliin
 *   muuttujaan ulostulot ja pidetään voimassa ohjelman loppuun, jotta
 *   kirjoitetut arvot säilyvät.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   0  - varaus onnistui
 *  -1  - virhe (ohjaimen avaus tai pinnien varaus epäonnistui)
 * ==================================================================== */
int alusta_ulostulot(void) {
    // Avataan GPIO-ohjain
    struct gpiod_chip *chip = gpiod_chip_open(CHIP_PATH);
    if (!chip) {
        perror("Virhe avattaessa /dev/gpiochip0");
        return -1;
    }

    // Luodaan asetus-, linja- ja pyyntökonfiguraatio-oliot
    struct gpiod_line_settings *settings = gpiod_line_settings_new();
    struct gpiod_line_config *line_cfg = gpiod_line_config_new();
    struct gpiod_request_config *req_cfg = gpiod_request_config_new();

    if (settings && line_cfg && req_cfg) {
        // Kaikki pinnit ulostuloiksi, alkuarvo matala
        gpiod_line_settings_set_direction(settings, GPIOD_LINE_DIRECTION_OUTPUT);
        gpiod_line_settings_set_output_value(settings, GPIOD_LINE_VALUE_INACTIVE);

        // Liitetään asetukset kaikkiin pinneihin kerralla
        if (gpiod_line_config_add_line_settings(line_cfg, ULOSTULO_PINNIT,
                                                ULOSTULO_MAARA, settings) == 0) {
            gpiod_request_config_set_consumer(req_cfg, "tilakone_ulostulot");   // nimi, joka näkyy esim. gpioinfo-komennossa
            ulostulot = gpiod_chip_request_lines(chip, req_cfg, line_cfg);      // varataan pinnit
        }
    }

    // Vapautetaan apuoliot (varattu pyyntö ei riipu niistä)
    if (req_cfg) gpiod_request_config_free(req_cfg);
    if (line_cfg) gpiod_line_config_free(line_cfg);
    if (settings) gpiod_line_settings_free(settings);
    gpiod_chip_close(chip);            // varattu pyyntö pysyy voimassa chipin sulkemisen jälkeen

    if (!ulostulot) {
        fprintf(stderr, "Virhe varattaessa ulostulopinnejä\n");
        return -1;
    }
    return 0;
}

/* ====================================================================
 * vapauta_ulostulot
 *
 * Kuvaus:
 *   Laskee kaikki ulostulopinnit matalaksi ja vapauttaa ne. Kutsutaan
 *   ohjelman lopussa tai virhetilanteessa.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   Ei mitään (void).
 * ==================================================================== */
void vapauta_ulostulot(void) {
    if (ulostulot) {
        // sammutetaan kaikki ennen vapautusta
        for (size_t i = 0; i < ULOSTULO_MAARA; i++) {
            gpiod_line_request_set_value(ulostulot, ULOSTULO_PINNIT[i],
                                         GPIOD_LINE_VALUE_INACTIVE);
        }
        gpiod_line_request_release(ulostulot);   // vapautetaan pinnit
        ulostulot = NULL;                        // merkitään, ettei pyyntöä enää ole
    }
}

/* ====================================================================
 * lue_gpio
 *
 * Kuvaus:
 *   Lukee yhden ulostulopinnin tilan. Pinnin pitää kuulua
 *   ULOSTULO_PINNIT-taulukkoon.
 *
 * Argumentit:
 *   pinni - luettavan pinnin numero (esim. 22)
 *
 * Palauttaa:
 *   1  - pinni on korkea
 *   0  - pinni on matala
 *  -1  - virhe (pinniä ei ole varattu tai luku epäonnistui)
 * ==================================================================== */
int lue_gpio(unsigned int pinni) {
    if (!ulostulot) {
        return -1;      // pinnejä ei ole varattu
    }
    enum gpiod_line_value val = gpiod_line_request_get_value(ulostulot, pinni);
    if (val == GPIOD_LINE_VALUE_ERROR) {
        fprintf(stderr, "Virhe luettaessa pinniä %u\n", pinni);
        return -1;
    }
    return (val == GPIOD_LINE_VALUE_ACTIVE) ? 1 : 0;
}

/* ====================================================================
 * kirjoita_gpio
 *
 * Kuvaus:
 *   Asettaa yhden ulostulopinnin korkeaksi tai matalaksi. Arvo säilyy,
 *   koska pinnit pidetään varattuina koko ohjelman ajan.
 *
 * Argumentit:
 *   pinni - asetettavan pinnin numero (esim. 17)
 *   arvo  - 1 = korkea, 0 = matala (muut arvot hylätään)
 *
 * Palauttaa:
 *   0  - arvo asetettiin
 *  -1  - virhe (virheellinen arvo, pinnejä ei ole varattu tai kirjoitus epäonnistui)
 * ==================================================================== */
int kirjoita_gpio(unsigned int pinni, int arvo) {
    if (arvo != 0 && arvo != 1) {
        fprintf(stderr, "Virhe: arvon on oltava 0 tai 1\n");
        return -1;
    }
    if (!ulostulot) {
        return -1;
    }
    return gpiod_line_request_set_value(ulostulot, pinni,
        (arvo == 1) ? GPIOD_LINE_VALUE_ACTIVE : GPIOD_LINE_VALUE_INACTIVE);
}

// ---------------------------------------------------------------
// Potentiometri
// ---------------------------------------------------------------

/* ====================================================================
 * luo_linja_asetukset   (sisäinen apufunktio, static)
 *
 * Kuvaus:
 *   Luo asetuskokonaisuuden kahdelle pinnille (A ja B), joista jokaiselle
 *   annetaan oma suunta (tulo/ulostulo) ja ulostulon alkuarvo.
 *   Potentiometrin mittaus vaihtelee kahden tällaisen asetuksen välillä.
 *
 * Argumentit:
 *   pin_a, dir_a, val_a - pinni A: numero, suunta, alkuarvo (jos ulostulo)
 *   pin_b, dir_b, val_b - pinni B: numero, suunta, alkuarvo (jos ulostulo)
 *
 * Palauttaa:
 *   Osoitin uuteen gpiod_line_config-olioon, joka pitää myöhemmin
 *   vapauttaa funktiolla gpiod_line_config_free.
 *   NULL, jos muistin varaus epäonnistui.
 * ==================================================================== */
static struct gpiod_line_config *luo_linja_asetukset(
    unsigned int pin_a, enum gpiod_line_direction dir_a, enum gpiod_line_value val_a,
    unsigned int pin_b, enum gpiod_line_direction dir_b, enum gpiod_line_value val_b
) {
    struct gpiod_line_config *cfg = gpiod_line_config_new();
    struct gpiod_line_settings *set_a = gpiod_line_settings_new();
    struct gpiod_line_settings *set_b = gpiod_line_settings_new();

    // Jos jokin varaus epäonnistui, vapautetaan onnistuneet ja palautetaan NULL
    if (!cfg || !set_a || !set_b) {
        if (set_a) gpiod_line_settings_free(set_a);
        if (set_b) gpiod_line_settings_free(set_b);
        if (cfg) gpiod_line_config_free(cfg);
        return NULL;
    }

    // Pinni A: suunta ja (ulostulolle) alkuarvo
    gpiod_line_settings_set_direction(set_a, dir_a);
    if (dir_a == GPIOD_LINE_DIRECTION_OUTPUT) {
        gpiod_line_settings_set_output_value(set_a, val_a);
    }

    // Pinni B: suunta ja (ulostulolle) alkuarvo
    gpiod_line_settings_set_direction(set_b, dir_b);
    if (dir_b == GPIOD_LINE_DIRECTION_OUTPUT) {
        gpiod_line_settings_set_output_value(set_b, val_b);
    }

    // Liitetään asetukset pinneihin
    gpiod_line_config_add_line_settings(cfg, &pin_a, 1, set_a);
    gpiod_line_config_add_line_settings(cfg, &pin_b, 1, set_b);

    // Asetusoliot voi vapauttaa, koska cfg on ottanut niistä oman kopionsa
    gpiod_line_settings_free(set_a);
    gpiod_line_settings_free(set_b);

    return cfg;
}

/* ====================================================================
 * alusta_potentiometri
 *
 * Kuvaus:
 *   Valmistelee yhden potentiometrin mittausta varten: avaa GPIO-ohjaimen,
 *   luo purku- ja latausasetukset, varaa pinnit (aluksi purkuasetuksella)
 *   ja tallentaa skaalausrajat rakenteeseen.
 *
 * Argumentit:
 *   pot       - alustettava Potentiometri-rakenne
 *   pin_a     - pinnin A numero
 *   pin_b     - pinnin B numero (tämän tila luetaan mittauksessa)
 *   min_arvo  - raakalukema, jota vastaa 0 %
 *   max_arvo  - raakalukema, jota vastaa 100 %
 *   kuluttaja - nimi, joka näkyy pinnin varaajana (esim. "potentiometri_1")
 *
 * Palauttaa:
 *   0  - alustus onnistui
 *  -1  - virhe (kaikki jo varatut resurssit vapautetaan ennen paluuta)
 * ==================================================================== */
int alusta_potentiometri(struct Potentiometri *pot,
                         unsigned int pin_a, unsigned int pin_b,
                         unsigned long min_arvo, unsigned long max_arvo,
                         const char *kuluttaja) {
    // Alustetaan kaikki kentät tunnettuihin arvoihin
    pot->chip = NULL;
    pot->request = NULL;
    pot->purku_cfg = NULL;
    pot->lataus_cfg = NULL;
    pot->pin_a = pin_a;
    pot->pin_b = pin_b;
    pot->min_arvo = min_arvo;
    pot->max_arvo = max_arvo;

    // Avataan GPIO-ohjain
    pot->chip = gpiod_chip_open(CHIP_PATH);
    if (!pot->chip) {
        perror("Virhe avattaessa /dev/gpiochip0 potentiometrille");
        return -1;
    }

    // Purkuvaihe: A = tulo, B = ulostulo matala (kondensaattori purkautuu)
    pot->purku_cfg = luo_linja_asetukset(
        pin_a, GPIOD_LINE_DIRECTION_INPUT, GPIOD_LINE_VALUE_INACTIVE,
        pin_b, GPIOD_LINE_DIRECTION_OUTPUT, GPIOD_LINE_VALUE_INACTIVE
    );

    // Latausvaihe: A = ulostulo korkea, B = tulo (B:n nousua mitataan)
    pot->lataus_cfg = luo_linja_asetukset(
        pin_a, GPIOD_LINE_DIRECTION_OUTPUT, GPIOD_LINE_VALUE_ACTIVE,
        pin_b, GPIOD_LINE_DIRECTION_INPUT, GPIOD_LINE_VALUE_INACTIVE
    );

    // Jos jokin varaus epäonnistui, vapautetaan kaikki ja palautetaan virhe
    struct gpiod_request_config *req_cfg = gpiod_request_config_new();
    if (!pot->purku_cfg || !pot->lataus_cfg || !req_cfg) {
        if (req_cfg) gpiod_request_config_free(req_cfg);
        if (pot->purku_cfg) gpiod_line_config_free(pot->purku_cfg);
        if (pot->lataus_cfg) gpiod_line_config_free(pot->lataus_cfg);
        gpiod_chip_close(pot->chip);
        pot->chip = NULL;
        pot->purku_cfg = NULL;
        pot->lataus_cfg = NULL;
        return -1;
    }

    // Varataan pinnit aluksi purkuasetuksella
    gpiod_request_config_set_consumer(req_cfg, kuluttaja);
    pot->request = gpiod_chip_request_lines(pot->chip, req_cfg, pot->purku_cfg);
    gpiod_request_config_free(req_cfg);

    // Pinnien varaus epäonnistui (esim. pinni on jo toisen ohjelman käytössä)
    if (!pot->request) {
        perror("Virhe varattaessa potentiometrin pinnejä");
        gpiod_line_config_free(pot->purku_cfg);
        gpiod_line_config_free(pot->lataus_cfg);
        gpiod_chip_close(pot->chip);
        pot->chip = NULL;
        pot->purku_cfg = NULL;
        pot->lataus_cfg = NULL;
        return -1;
    }

    return 0;
}

/* ====================================================================
 * lue_potentiometri
 *
 * Kuvaus:
 *   Mittaa potentiometrin arvon latausajan avulla (RC-mittaus):
 *     1. Purkuvaihe: pinnit asetetaan purkuasetukselle ja odotetaan 4 ms,
 *        jotta kondensaattori purkautuu.
 *     2. Latausvaihe: pinnit vaihdetaan lataukselle ja lasketaan, montako
 *        silmukkakierrosta kuluu, ennen kuin pinni B nousee korkeaksi.
 *   Mitä suurempi vastus (potentiometrin asento), sitä hitaampi lataus ja
 *   sitä suurempi laskuri.
 *
 * Argumentit:
 *   pot - alustettu Potentiometri-rakenne (ks. alusta_potentiometri)
 *
 * Palauttaa:
 *   >= 0  - raakalukema (silmukkakierrosten lukumäärä)
 *   -1    - aikakatkaisu (laskuri ylitti POT_AIKAKATKAISU_MAX)
 *
 * Huomio:
 *   Lukema on kierrosten määrä, ei sekunteja, joten se riippuu suorittimen
 *   nopeudesta. Siksi skaalausrajat (MIN/MAX) täytyy kalibroida laitteelle.
 * ==================================================================== */
long lue_potentiometri(struct Potentiometri *pot) {
    // 1. Purkuvaihe (4 ms)
    gpiod_line_request_reconfigure_lines(pot->request, pot->purku_cfg);
    usleep(4000);

    // 2. Latausajan mittaus aikakatkaisulla
    unsigned long laskuri = 0;   // kierroslaskuri, kasvaa kunnes pinni B nousee
    gpiod_line_request_reconfigure_lines(pot->request, pot->lataus_cfg);

    while (gpiod_line_request_get_value(pot->request, pot->pin_b) == GPIOD_LINE_VALUE_INACTIVE) {
        laskuri++;
        if (laskuri >= POT_AIKAKATKAISU_MAX) {
            return -1; // Aikakatkaisu
        }
    }

    return (long)laskuri;
}

/* ====================================================================
 * laske_prosentti
 *
 * Kuvaus:
 *   Muuntaa potentiometrin raakalukeman prosenttiarvoksi lineaarisesti
 *   välille 0-100. Rajojen ulkopuoliset arvot rajataan: min_arvo tai alle
 *   antaa 0 ja max_arvo tai yli antaa 100.
 *
 * Argumentit:
 *   pot        - potentiometri, jonka min_arvo ja max_arvo määräävät skaalauksen
 *   raaka_arvo - lue_potentiometri-funktion palauttama lukema
 *
 * Palauttaa:
 *   0...100  - prosenttiarvo
 *   -1       - virhe (raaka_arvo < 0 eli mittaus epäonnistui, tai max_arvo <= min_arvo)
 * ==================================================================== */
int laske_prosentti(const struct Potentiometri *pot, long raaka_arvo) {
    if (raaka_arvo < 0 || pot->max_arvo <= pot->min_arvo) {
        return -1;
    }

    unsigned long arvo = (unsigned long)raaka_arvo;
    if (arvo <= pot->min_arvo) return 0;         // alle minimin: 0 %
    if (arvo >= pot->max_arvo) return 100;       // yli maksimin: 100 %

    // lineaarinen skaalaus: (arvo - min) / (max - min) * 100
    return (int)(((arvo - pot->min_arvo) * 100UL) / (pot->max_arvo - pot->min_arvo));
}

/* ====================================================================
 * vapauta_potentiometri
 *
 * Kuvaus:
 *   Vapauttaa potentiometrin varaamat resurssit (pinnit, asetukset ja
 *   GPIO-ohjaimen) ja nollaa osoittimet. Turvallinen kutsua myös, jos
 *   alustus on epäonnistunut tai osa resursseista on jo vapautettu.
 *
 * Argumentit:
 *   pot - vapautettava Potentiometri-rakenne
 *
 * Palauttaa:
 *   Ei mitään (void).
 * ==================================================================== */
void vapauta_potentiometri(struct Potentiometri *pot) {
    if (pot->request) gpiod_line_request_release(pot->request);
    if (pot->purku_cfg) gpiod_line_config_free(pot->purku_cfg);
    if (pot->lataus_cfg) gpiod_line_config_free(pot->lataus_cfg);
    if (pot->chip) gpiod_chip_close(pot->chip);
    pot->request = NULL;
    pot->purku_cfg = NULL;
    pot->lataus_cfg = NULL;
    pot->chip = NULL;
}

// ---------------------------------------------------------------
// Viestintä
// ---------------------------------------------------------------

/* ====================================================================
 * laheta_JSON
 *
 * Kuvaus:
 *   Muodostaa yhden JSON-viestin ja lähettää sen Windows-asiakkaalle
 *   (client_fd). Viestin muoto on:
 *       {"id": <id>, "status": <0/1>, "value": <arvo>}\n
 *   Rivinvaihto viestin lopussa erottaa viestit toisistaan.
 *
 * Argumentit:
 *   id     - mitä viesti koskee, yleensä pinnin numero (esim. 22, 23, 27)
 *   status - true = onnistui/kunnossa, false = virhe
 *   value  - mitattu tai luettu arvo (esim. prosentti tai 0/1, -1 = virhe)
 *
 * Palauttaa:
 *   Ei mitään (void).
 *
 * Huomioita:
 *   - Jos asiakasta ei ole kytketty (client_fd = -1), send epäonnistuu
 *     hiljaa.
 *   - Jos asiakas on juuri katkaissut yhteyden, send voi laukaista
 *     SIGPIPE-signaalin, joka päättää ohjelman. Sen voi estää kutsulla
 *     signal(SIGPIPE, SIG_IGN) tai lipulla MSG_NOSIGNAL.
 * ==================================================================== */
void laheta_JSON(int id, bool status, int value) {
    char json_reply[128];   // lähetettävä viesti
    snprintf(json_reply, sizeof(json_reply),
             "{\"id\": %d, \"status\": %d, \"value\": %d}\n", id, status, value);
    send(client_fd, json_reply, strlen(json_reply), 0);
}

// ---------------------------------------------------------------
// Tilakone
// ---------------------------------------------------------------

/* ====================================================================
 * paivita_tilakone
 *
 * Kuvaus:
 *   Tilakoneen ydin. Suorittaa annetun tilan toiminnot kerran (yksi
 *   "askel") ja palauttaa tilan, johon siirrytään seuraavaksi. Tilat:
 *
 *   TILA_ODOTUS     - lähettää tilan ja akun arvon asiakkaalle, mittaa
 *                     akun. Palaa aina odotustilaan.
 *   TILA_KAYNNISTYS - avaa syötöt (pinnit 23, 22), antaa startin (pinni 25),
 *                     tarkistaa akun, polttoaineen sekä syöttöjen tilan ja
 *                     odottaa 3 s. Jos jokin tarkistus epäonnistuu, palaa
 *                     tilaan ODOTUS, muuten siirtyy tilaan KAYNNISSA.
 *   TILA_KAYNNISSA  - lopettaa startin (pinni 25). Kun tapahtuma on
 *                     TAPAHTUMA_KAYNNISSA_PYORII, tarkistaa polttoaineen
 *                     (alle 5 % -> SAMMUTUS) ja virran syötön
 *                     (ei päällä -> SAMMUTUS).
 *   TILA_SAMMUTUS   - painaa sammutuspainiketta (pinni 26), katkaisee
 *                     polttoaineen ja virran syötön ja tarkistaa, että virta
 *                     on katkennut (enintään 5 yritystä, joiden välissä 3 s).
 *                     Palaa tilaan ODOTUS.
 *
 * Argumentit:
 *   nykyinen_tila - tila, jonka toiminnot suoritetaan
 *   tapahtuma     - mikä tapahtuma tilaan johti (TAPAHTUMA_ODOTUS_PYORII,
 *                   TAPAHTUMA_KAYNNISSA_PYORII, TAPAHTUMA_SAMMUTUS tai
 *                   TAPAHTUMA_NULL). Tällä hetkellä vaikuttaa vain tiloissa
 *                   ODOTUS ja KAYNNISSA.
 *
 * Palauttaa:
 *   Seuraava tila (Tila). Tuntemattomalle tilalle palautetaan sama tila.
 *
 * Sivuvaikutukset:
 *   Funktio kirjoittaa GPIO-pinnejä, lähettää JSON-viestejä asiakkaalle,
 *   tulostaa konsoliin ja päivittää globaaleja muuttujia (akun_tila,
 *   polttoaineen_tila, virran_syotto jne.). Tilassa KAYNNISTYS ja
 *   SAMMUTUS se myös odottaa sleep-kutsuilla (3 s kerrallaan), jolloin
 *   pääsilmukka ei sillä aikaa lue komentoja.
 * ==================================================================== */
// Tilakone käsittää neljän tilan käsittelyn
// Käsittely tehdään switch - case rakenteena.
// jokainen tilan käsittely on oma case.
// Näiden casejen eteen tulevat erilaiset
// hätätilanteiden käsittelyt if-lauseina.
Tila paivita_tilakone(Tila nykyinen_tila, Tapahtuma tapahtuma) {
    // Hätätilanteiden käsittelyt

    // tilakone toimii
    switch (nykyinen_tila) {
        // TILA_ODOTUS
        /*Odotus:
Akun tilan tarkkailu, varoitukset jos liian vähän.
-- potentiometri jolla voi säätää akun tilaa simuloivan arvon jota pienentämällä voidaan tarkistaa että mm error viestii generoituu jos se on liian pieni.
Akku pitää raspberry kokojan päällä.
--softa on myös kokoajan päällä. eli softa polkaistaan päälle ja sen jälkeen se toimii ikiloopissa.
--Siirtyminen käynnistyssekvenssiin käyttäjän herätteellä.  */
        case TILA_ODOTUS:
            printf("TILA_ODOTUS\n");
            // Kerrotaan asiakkaalle: odotustilassa (pinni 17) ja akun viimeisin arvo.
            // Huom: akun_tila on edellisen kierroksen arvo, koska uusi mittaus tehdään vasta alempana.
            laheta_JSON(LINE_OFFSET_17, true, 1);
            laheta_JSON(POT1_PIN_A, true, akun_tila);
            if (tapahtuma == TAPAHTUMA_ODOTUS_PYORII) {
                printf("Teen odotustilan normitoimintaa...\n");
                // Mitataan akun tila ja arvioidaan sitä
                if (hae_akun_tila() == true) {
                    printf("akun luku onnistui\n");
                    printf("akun arvo %d\n", akun_tila);
                    if (akun_tila >= 5) {
                        printf("akkua tarpeeksi\n");
                    }
                    else {
                        printf("akkua liian vähän\n");
                    }
                }
                else {
                    printf("akun luku epäonnistui\n");
                }
            }
            return TILA_ODOTUS;

        // TILA_KAYNNISTYS
        /*Käynnistyssekvenssi:
1.Tarkistus bensan tilasta.
-- potentiometri jolla voi säätää akun tilaa simuloivan arvon jota pienentämällä voidaan tarkistaa että mm error viestii generoituu jos se on liian pieni.
--Jos liian pieni palataan odotus tilaan.
2. akun tilan tarkistus.
-- potentiometri jolla voi säätää akun tilaa simuloivan arvon jota pienentämällä voidaan tsarkistaa että mm error viestii generoituu jos se on liian pieni.
--Jos liian pieni palataan odotus tilaan.
3. tarkistus onko bensan syöttö päällä
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi bensapumppua)
4. bensan syöttö päälle häläri jos hämminkiä
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi bensapumppua)
--jos ongelmia palataan odotus tilaan.
5. Virrat päälle. häläri jos hämminkiä
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi virtoja)
--jos ongelmia palataan odotus tilaan.
6. Startin käyttäminen (n 3 s parametrisoitava) (optiona ledi joka simuloi käynnistystä)
7. Output perusteella tsekkaus että sähköä tulee n 5 s jälkeen (voi laajentaa niin että sähkön tuottoa pollataan kokoajan)
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi virtoja)
-- jos sähköä ei tule niin lähetetään error viesti. tämän jälkeen käyttäjä tarkistaa bensan syötön ja virrat ja päättää painaako start nappia uudelleen.
-- Jos onnistuu mennään käynnissä tilaan */
        case TILA_KAYNNISTYS:
            printf("TILA_KAYNNISTYS\n");
            // virran syoton avaaminen on vain simulaatiota realimaailmassa agregaatti tekee sen itse.
            kirjoita_gpio(23, 1);   // virran syotto taloon avataan
            kirjoita_gpio(22, 1);   // polttoaineen syotto avataan
            kirjoita_gpio(25, 1);   // startti


            // Vaihe 1: akun tarkistus. Jos akkua on alle 5 % tai luku epäonnistuu, palataan odotukseen.
            if (hae_akun_tila() == true) {
                printf("akun luku onnistui\n");
                printf("akun arvo %d\n", akun_tila);
                if (akun_tila >= 5) {
                    printf("akkua tarpeeksi\n");
                }
                else {
                    printf("akkua liian vähän\n");
                    return TILA_ODOTUS;
                }
            }
            else {
                printf("akun luku epäonnistui\n");
                return TILA_ODOTUS;
            }

            // Vaihe 2: polttoaineen tarkistus. Arvo lähetetään asiakkaalle joka tapauksessa.
            // Jos polttoainetta on alle 5 % tai luku epäonnistuu, palataan odotukseen.
            if (hae_polttoaine_maara() == true) {
                printf("polttoaineen luku onnistui\n");
                printf("polttoaineen maara %d\n", polttoaineen_tila);
                if (polttoaineen_tila >= 5) {
                    laheta_JSON(POT2_PIN_A, true, polttoaineen_tila);
                    printf("polttoainetta tarpeeksi\n");
                }
                else {
                    laheta_JSON(POT2_PIN_A, true, polttoaineen_tila);
                    printf("polttoainetta liian vähän\n");
                    return TILA_ODOTUS;
                }
            }
            else {
                laheta_JSON(POT2_PIN_A, false, polttoaineen_tila);
                printf("polttoaineen luku epäonnistui\n");
                return TILA_ODOTUS;
            }
            //kirjoita_gpio(22, 0); //testi

            // Vaihe 3: varmistetaan, että polttoaineen syöttö (pinni 22) on oikeasti päällä.
            // Funktio palauttaa -1 lukuvirheessä, muuten 0 tai 1.
            if (hae_polttoaineen_syotto() != -1) {
                printf("polttoaineen syoton luku onnistui\n");
                printf("polttoaineen syotto %d\n", polttoaineen_syotto);
                if (polttoaineen_syotto == 1) {
                    printf("polttoaineen syotto paalla\n");
                    laheta_JSON(LINE_OFFSET_22, true, 1);
                }
                else {
                    printf("polttoaineen syotto ei ole paalla\n");
                    laheta_JSON(LINE_OFFSET_22, true, 0);
                    return TILA_ODOTUS;
                }
            }
            else {
                printf("polttoaineen luku epaonnistui\n");
                laheta_JSON(LINE_OFFSET_22, false, -1);
                return TILA_ODOTUS;
            }
            //kirjoita_gpio(23, 0); //testi

            // Vaihe 4: varmistetaan, että virran syöttö (pinni 23) on päällä.
            if (hae_virran_syotto() != -1) {
                printf("virran syoton luku onnistui\n");
                printf("virran syotto %d\n", virran_syotto);
                if (virran_syotto == 1) {
                    printf("virran syotto paalla\n");
                    laheta_JSON(LINE_OFFSET_23, true, 1);
                }
                else{
                    printf("virran syotto ei ole paalla\n");
                    laheta_JSON(LINE_OFFSET_23, true, 0);
                    return TILA_ODOTUS;
                }
            }
            else {
                printf("virran syoton luku epaonnistui\n");
                laheta_JSON(LINE_OFFSET_23, false, -1);
                return TILA_ODOTUS;
            }
            sleep(3);                  // simuloidaan käynnistykseen kuluvaa aikaa (3 s)
            return TILA_KAYNNISSA;     // kaikki tarkistukset läpäisty

        // TILA_KAYNNISSA
        /*Käynnissä ollessa:
1. käynnissä ollessa pollaus sähkön syötöstä se että mökkiin menee virtaa.
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi virtoja)
--Jos sähköä ei kulje siirtyminen sammutustila.
2. Tarkistus bensan tilasta. Käynnissä ollessa varoituksia kun bensaa 30 & ja 20 % ja 10% (Tämä voisi olla stringi joka on näkyvillä kokoajan lukema vain vaihtuu)
automaattinen sammutus jos bensaa alle 5 % jäljellä. Siityminen sammutus tilaan.
-- potentiometri jolla voi säätää akun tilaa simuloivan arvon jota pienentämällä voidaan tarkistaa että mm error viestii generoituu jos se on liian pieni.
--Sammutustilaan siirtyminen käyttäjän antamalla herätteellä.
*/
        case TILA_KAYNNISSA:
            printf("TILA_KAYNNISSA\n");
            laheta_JSON(LINE_OFFSET_27, true, 1);   // kerrotaan asiakkaalle: käynnissä-tila (pinni 27)
            kirjoita_gpio(25, 0);   // startti pois, käynnistys on valmis


            if (tapahtuma == TAPAHTUMA_KAYNNISSA_PYORII) {
                printf("Teen käynnissätilan normitoimintaa...\n");
                // Polttoaineen seuranta: alle 5 % käynnistää automaattisen sammutuksen
                if (hae_polttoaine_maara() == true) {
                    printf("polttoaineen luku onnistui\n");
                    printf("polttoaineen maara %d\n", polttoaineen_tila);
                    if (polttoaineen_tila >= 5) {
                        printf("polttoainetta tarpeeksi\n");
                        laheta_JSON(POT2_PIN_A, true, polttoaineen_tila);
                    }
                    else {
                        printf("polttoainetta liian vähän\n");
                        laheta_JSON(POT2_PIN_A, true, polttoaineen_tila);
                        return TILA_SAMMUTUS;
                    }
                }
                else {
                    printf("polttoaineen luku epäonnistui\n");
                    laheta_JSON(POT2_PIN_A, false, polttoaineen_tila);
                    return TILA_SAMMUTUS;
                }

                //kirjoita_gpio(23, 0);   // virran syotto taloon avataan
                // Virran syötön seuranta: jos virta katkeaa, siirrytään sammutukseen
                if (hae_virran_syotto() != -1) {
                    printf("virran syoton luku onnistui\n");
                    printf("virran syotto %d\n", virran_syotto);
                    //kirjoita_gpio(23, 0);   // virran syotto taloon avataan
                    if (virran_syotto == true) {
                        printf("virran syotto paalla\n");
                        laheta_JSON(LINE_OFFSET_23, true, 1);
                    }
                    else {
                        printf("virran syotto ei ole paalla\n");
                        laheta_JSON(LINE_OFFSET_23, true, 0);
                        return TILA_SAMMUTUS;
                    }
                }
                else {
                    printf("virran syoton luku epäonnistui\n");
                    laheta_JSON(LINE_OFFSET_23, false, -1);
                    return TILA_SAMMUTUS;
                }
 /*
                    Tähän käynnissä-tilan akun, polttoaineen ja virran syötön
                    tarkistukset (ks. vanha versio).
                    */
            }
            return TILA_KAYNNISSA;

        // TILA_SAMMUTUS
        /*Sammutus:
1. Erillinen nappi joka keskeyttää bensan syötön
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi bensapumppua)
2. virrat pois
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi virtoja)
3. Output perusteella tsekkaus että sähköä ei tule n 5 s jälkeen
--Tarkistus pinnin tilaa mittaamalla. (optiona ledi joka simuloi virtoja)
4. Jos ei onnistu 4 kertaa yritetään käynnistää uudelleen ja perään sammuttaa bensan syöttö. JOs ei onnistu niin sammutetaan vain virta ja ootellaa bensan loppumista.
--palataan odotus tilaan.*/
        case TILA_SAMMUTUS:
            printf("TILA_SAMMUTUS\n");

            // Yritetään sammuttaa enintään 5 kertaa. Silmukka päättyy heti, kun virta on katkennut.
            for (int i = 0; i < 5; i++) {
                kirjoita_gpio(26, 1);          // simuloidaan polttoaineen syotön sammutuspainikkeen painallusta
                sleep(3);                      // odotetaan 3 s
                sammuta_polttoaineen_syotto(); // painike painettuna -> polttoaineen syöttö (22) alas
                kirjoita_gpio(23, 0);          // virran syöttö pois
                kirjoita_gpio(27, 0);          // käynnissä-tila pois
                kirjoita_gpio(26, 0);          // painike ylös

                //kirjoita_gpio(23, 1); //testi
                // Tarkistetaan, onko virta oikeasti katkennut
                if (hae_virran_syotto() != -1) {
                    printf("virran syoton luku onnistui\n");
                    printf("virran syoton arvo %d\n", virran_syotto);
                    if (virran_syotto == 1) {
                        printf("virran syotto ei katkennut\n");
                        laheta_JSON(LINE_OFFSET_23, true, 1);
                        printf("%d yritys\n", i + 1);
                    }
                    else {
                        printf("virran syotto ei ole paalla\n");
                        laheta_JSON(LINE_OFFSET_23, true, 0);
                        break;                 // virta katkesi, sammutus onnistui
                    }
                }
                else {
                    printf("virran syoton luku epaonnistui\n");
                    laheta_JSON(LINE_OFFSET_23, false, -1);
                }
            }
            return TILA_ODOTUS;
    }

    return nykyinen_tila;   // tuntematon tila: pysytään nykyisessä
}

/* ====================================================================
 * vapauta_kaikki   (sisäinen apufunktio, static)
 *
 * Kuvaus:
 *   Vapauttaa kaikki GPIO-resurssit: molemmat potentiometrit ja
 *   ulostulopinnit. Kutsutaan ennen ohjelman päättymistä.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   Ei mitään (void).
 * ==================================================================== */
// Vapauttaa kaikki GPIO-resurssit
static void vapauta_kaikki(void) {
    vapauta_potentiometri(&pot1);
    vapauta_potentiometri(&pot2);
    vapauta_ulostulot();
}

// ---------------------------------------------------------------
// main
// ---------------------------------------------------------------

/* ====================================================================
 * main
 *
 * Kuvaus:
 *   Ohjelman pääfunktio. Alustaa GPIO-pinnit, potentiometrit ja
 *   TCP-palvelimen. Sen jälkeen ajaa pääsilmukkaa sekunnin välein:
 *     1. Hyväksyy uuden asiakkaan, jos yhtään ei ole kytkettynä.
 *     2. Lukee asiakkaan komennon (KAYNNISTYS tai SAMMUTUS) ilman
 *        blokkausta ja siirtää tilakoneen vastaavaan tilaan.
 *     3. Ajaa nykyisen tilan normaalin kierroksen ja asettaa pinnit
 *        tilan mukaan.
 *   Silmukka päättyy, kun käyttäjä painaa Ctrl+C. Lopuksi resurssit
 *   vapautetaan.
 *
 * Argumentit:
 *   Ei argumentteja.
 *
 * Palauttaa:
 *   0             - ohjelma päättyi normaalisti
 *   EXIT_FAILURE  - alustus epäonnistui (GPIO, potentiometri, socket tai bind)
 * ==================================================================== */
int main(void) {
    // Ohjelman alussa ollaan aina odotus tilassa
    tilakone_status = TILA_ODOTUS; // Alkutila

    // Raspberry Pi kuuntelee Windowsilta käyttäjän antamia käskyjä
    // Tässä asetetaan Raspberry Pi valmiiksi kuuntelua varten
    signal(SIGINT, handle_sigint); // Clean exit on Ctrl+C

    /* ---------- Vaihe 1: GPIO-resurssien alustus ---------- */

    // Ulostulopinnit varataan kerran ja pidetään varattuna koko ajon ajan
    if (alusta_ulostulot() < 0) {
        return EXIT_FAILURE;
    }

    // Akun potentiometri. Jos epäonnistuu, vapautetaan jo varatut pinnit.
    if (alusta_potentiometri(&pot1, POT1_PIN_A, POT1_PIN_B, POT1_MIN_ARVO, POT1_MAX_ARVO, "potentiometri_1") < 0) {
        vapauta_ulostulot();
        return EXIT_FAILURE;
    }

    // Polttoaineen potentiometri. Jos epäonnistuu, vapautetaan edelliset.
    if (alusta_potentiometri(&pot2, POT2_PIN_A, POT2_PIN_B, POT2_MIN_ARVO, POT2_MAX_ARVO, "potentiometri_2") < 0) {
        vapauta_potentiometri(&pot1);
        vapauta_ulostulot();
        return EXIT_FAILURE;
    }

    printf("Luetaan kahta potentiometriä (Pot1: GPIO %d/%d, Pot2: GPIO %d/%d). Lopeta Ctrl+C.\n\n",
           POT1_PIN_A, POT1_PIN_B, POT2_PIN_A, POT2_PIN_B);

    /* ---------- Vaihe 2: TCP-palvelimen luonti ---------- */

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);   // kuunteleva socket (TCP, IPv4)
    if (server_fd < 0) {
        perror("socket");
        vapauta_kaikki();
        return EXIT_FAILURE;
    }

    // Sallitaan portin uudelleenkäyttö heti ohjelman uudelleenkäynnistyksessä
    int opt = 1;   // asetuksen arvo: 1 = päällä
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    // Set server socket to non-blocking so accept() does not pause the loop
    fcntl(server_fd, F_SETFL, O_NONBLOCK);

    // Palvelimen osoite: kaikki verkkoliitännät, portti PORT
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = INADDR_ANY,
        .sin_port = htons(PORT)
    };

    // Sidotaan socket osoitteeseen. Epäonnistuu esim. jos portti on jo käytössä.
    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        vapauta_kaikki();
        return EXIT_FAILURE;
    }

    listen(server_fd, 3);   // kuunteluun, enintään 3 odottavaa yhteyspyyntöä
    printf("Running continuous loop and listening on port %d (Ctrl+C to stop)...\n", PORT);

    char buffer[32];   // asiakkaalta luettu komento (esim. "KAYNNISTYS")

    /* ---------- Vaihe 3: pääsilmukka ---------- */

    // Ohjelma pyörittää ikiluuppia kuunnellen käskyjä
    // ja toteuttaen mittauksia
    while (running) {
        // 1. Accept new Windows client if none is connected
        // Non-blocking accept palaa heti: negatiivinen arvo tarkoittaa, ettei yhteyttä ole vielä tulossa
        if (client_fd < 0) {
            client_fd = accept(server_fd, NULL, NULL);
            if (client_fd >= 0) {
                fcntl(client_fd, F_SETFL, O_NONBLOCK);   // myös asiakkaan socket non-blocking-tilaan
                printf("Windows client connected!\n");
                //laheta_JSON(POT1_PIN_A, true, akun_tila);
            }
        }

        // 2. If connected, check if any command arrived without blocking
        if (client_fd >= 0) {
            memset(buffer, 0, sizeof(buffer));
            int bytes = read(client_fd, buffer, sizeof(buffer) - 1);   // palaa heti, vaikka dataa ei olisi

            if (bytes > 0) {
                // reagoi käyttäjän antamiin käskyihin ensin
                if (strncmp(buffer, "KAYNNISTYS", 10) == 0) {
                    // Käynnistyskomento: siirrytään käynnistystilaan ja ajetaan sekvenssi heti.
                    // Palautettu tila on KAYNNISSA (onnistui) tai ODOTUS (epäonnistui).
                    printf("KAYNNISTYS\n");
                    tilakone_status = TILA_KAYNNISTYS;
                    tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_NULL);
                    //laheta_JSON(LINE_OFFSET_27, true, 1);
                }
                else if (strncmp(buffer, "SAMMUTUS", 8) == 0) {
                    // Sammutuskomento: siirrytään sammutustilaan ja ajetaan sammutus heti.
                    printf("SAMMUTUS\n");
                    tilakone_status = TILA_SAMMUTUS;
                    tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_NULL);

                    //char json_reply[128];
                    //snprintf(json_reply, sizeof(json_reply),
                     //        "{\"status\":\"ok\",\"gpio\":%d,\"led\":\"OFF\"}\n", LINE_OFFSET_27);
                    //send(client_fd, json_reply, strlen(json_reply), 0);
                    //laheta_JSON(LINE_OFFSET_17, true, 1);
                }
            }
            else if (bytes == 0 || (bytes < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                // bytes == 0: asiakas sulki yhteyden. Negatiivinen muu kuin EAGAIN/EWOULDBLOCK: virhe.
                // (EAGAIN/EWOULDBLOCK tarkoittaa vain, ettei dataa ole juuri nyt.)
                printf("Client disconnected. Waiting for new connection...\n");
                close(client_fd);
                client_fd = -1;
            }
        }

        // 3. Do any continuous background work here (e.g., blinking, sensor checks)
        // jos käskyjä ei ole, aja nykyistä tilaa
        // Jokainen tila ajetaan oman if-lohkonsa kautta, ja pinnit asetetaan tilan mukaan.
        if (tilakone_status == TILA_ODOTUS) {
            tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_ODOTUS_PYORII);
            kirjoita_gpio(17, 1);   // odotustila päällä
            kirjoita_gpio(27, 0);   // käynnissä-tila pois
            kirjoita_gpio(22, 0);   // polttoaineen syöttö pois
            kirjoita_gpio(23, 0);   // virran syöttö pois
        }

        if (tilakone_status == TILA_KAYNNISSA) {
            tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_KAYNNISSA_PYORII);
            kirjoita_gpio(17, 0);   // odotustila pois
            kirjoita_gpio(27, 1);   // käynnissä-tila päällä
            kirjoita_gpio(22, 1);   // polttoaineen syöttö päällä
            kirjoita_gpio(23, 1);   // virran syöttö päällä
        }

        // Jos edellinen lohko palautti TILA_SAMMUTUS, tämä lohko ajetaan samalla kierroksella
        if (tilakone_status == TILA_SAMMUTUS) {
            tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_SAMMUTUS);
            kirjoita_gpio(17, 0);   // kaikki tilapinnit pois sammutuksen jälkeen
            kirjoita_gpio(27, 0);
            kirjoita_gpio(22, 0);
            kirjoita_gpio(23, 0);
        }

        // mittaukset ja toiminnot tehdään sekunnin välein
        ODOTA_SEKUNTI();
    }

    /* ---------- Vaihe 4: siivous ---------- */

    // Ctrl+C päätti silmukan: suljetaan yhteydet ja vapautetaan pinnit
    if (client_fd >= 0) {
        close(client_fd);
    }
    close(server_fd);
    vapauta_kaikki();

    return 0;
}
