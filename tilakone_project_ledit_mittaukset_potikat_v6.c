// Raspberry Pi -tilakone: ohjaa GPIO-pinnejä ja kuuntelee komentoja TCP:llä
// Käännös: gcc -Wall -Wextra pi_tilakone.c -o pi_tilakone -lgpiod

// kirjastot
#include <stdio.h>
#include <gpiod.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>

#define CHIP_PATH "/dev/gpiochip0"
#define LINE_OFFSET_17 17
#define LINE_OFFSET_27 27
#define LINE_OFFSET_22 22
#define LINE_OFFSET_23 23
#define LINE_OFFSET_25 25
#define LINE_OFFSET_26 26
#define PORT 8080

// Ensimmäisen potentiometrin pinnit
#define POT1_PIN_A 18
#define POT1_PIN_B 24

// Toisen potentiometrin pinnit (ei käytä pinnejä 17, 18, 22, 23, 24, 27)
#define POT2_PIN_A 5
#define POT2_PIN_B 6

// Skaalauksen minimi- ja maksimivakiot (säädä kalibroinnin mukaan)
#define POT1_MIN_ARVO 2500UL
#define POT1_MAX_ARVO 100000UL

#define POT2_MIN_ARVO 50UL
#define POT2_MAX_ARVO 5400UL

// Aikakatkaisun maksimikierrosmäärä (estää ikuisen silmukan vikatilanteessa)
#define POT_AIKAKATKAISU_MAX 500000UL

// Sekunnin viive Windows ja POSIX järjestelmissä
#ifdef _WIN32
    #include <windows.h>
    #define ODOTA_SEKUNTI() Sleep(1000)
#else
    #include <unistd.h>
    #define ODOTA_SEKUNTI() sleep(1)
#endif

// määritykset

static volatile sig_atomic_t running = 1;

static void handle_sigint(int sig) {
    (void)sig;
    running = 0;
}

// Potentiometrin tiedot. Rakenne pitää määritellä ennen sitä käyttäviä
// funktioiden esittelyjä ja muuttujia.
struct Potentiometri {
    struct gpiod_chip *chip;
    struct gpiod_line_request *request;
    struct gpiod_line_config *purku_cfg;
    struct gpiod_line_config *lataus_cfg;
    unsigned int pin_a;
    unsigned int pin_b;
    unsigned long min_arvo;
    unsigned long max_arvo;
};

// ohjelma pyorii tilakoneena, jossa on neljä tilaa.
typedef enum {
    TILA_ODOTUS,
    TILA_KAYNNISTYS,
    TILA_KAYNNISSA,
    TILA_SAMMUTUS
} Tila;

// Määritellään tapahtumat (syötteet)
// Seuraavat tapahtumat ohjaavat tilakonetta.
// Ne ovat toimintoja, joita ohjelmassa tapahtuu.
typedef enum {
    TAPAHTUMA_ODOTUS_PYORII,
    TAPAHTUMA_KAYNNISSA_PYORII,
    TAPAHTUMA_SAMMUTUS,
    TAPAHTUMA_NULL // dummy tapahtuma
} Tapahtuma;

// muuttujat
int client_fd = -1;
bool polttoaineen_syotto = false;
int akun_tila = 0;
int polttoaineen_tila = 0;
bool virran_syotto = false;
Tila tilakone_status;
bool polttoaineen_syoton_sammuttaminen = false;
struct Potentiometri pot1, pot2;
bool polttoaineensyotonluku_onnistui = false; 

// Ulostulopinnit varataan kerran ohjelman alussa ja pidetään varattuna
// koko ajon ajan. Jos pyyntö vapautetaan, pinni palaa oletustilaansa
// eikä kirjoitettu arvo säily.
static struct gpiod_line_request *ulostulot = NULL;
static const unsigned int ULOSTULO_PINNIT[] = {
    LINE_OFFSET_17, LINE_OFFSET_22, LINE_OFFSET_23, LINE_OFFSET_27, LINE_OFFSET_25, LINE_OFFSET_26
};
#define ULOSTULO_MAARA (sizeof(ULOSTULO_PINNIT) / sizeof(ULOSTULO_PINNIT[0]))

// funktioiden esittelyt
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

// Palauttaa true, jos luku onnistui. Arvo tallennetaan muuttujaan akun_tila.
bool hae_akun_tila(void) {
    akun_tila = laske_prosentti(&pot1, lue_potentiometri(&pot1));
    return akun_tila >= 0;
}

// Palauttaa true, jos luku onnistui. Arvo tallennetaan muuttujaan polttoaineen_tila.
bool hae_polttoaine_maara(void) {
    polttoaineen_tila = laske_prosentti(&pot2, lue_potentiometri(&pot2));
    return polttoaineen_tila >= 0;
}

int hae_polttoaineen_syotto(void) {
    int arvo = lue_gpio(LINE_OFFSET_22);
    if (arvo < 0) {
        return -1;
    }
    return polttoaineen_syotto = (arvo == 1);

}

int hae_virran_syotto(void) {
    int arvo = lue_gpio(LINE_OFFSET_23);
        if (arvo < 0) {
        return -1;
    }
    return virran_syotto = (arvo == 1);
}

void sammuta_polttoaineen_syotto(void) {
    //jos polttoaineen sammutuskytkin on laitettu päälle niin kirjoitetaan 22 pinni alas eli polttoaineen syotto katkaistaan
    if (lue_gpio(26)==1){
        kirjoita_gpio(22, 0);
    }
}

// ---------------------------------------------------------------
// GPIO-ulostulot
// ---------------------------------------------------------------

// Varaa kaikki ulostulopinnit kerralla. Palauttaa 0 onnistuessa, -1 virheessä.
int alusta_ulostulot(void) {
    struct gpiod_chip *chip = gpiod_chip_open(CHIP_PATH);
    if (!chip) {
        perror("Virhe avattaessa /dev/gpiochip0");
        return -1;
    }

    struct gpiod_line_settings *settings = gpiod_line_settings_new();
    struct gpiod_line_config *line_cfg = gpiod_line_config_new();
    struct gpiod_request_config *req_cfg = gpiod_request_config_new();

    if (settings && line_cfg && req_cfg) {
        gpiod_line_settings_set_direction(settings, GPIOD_LINE_DIRECTION_OUTPUT);
        gpiod_line_settings_set_output_value(settings, GPIOD_LINE_VALUE_INACTIVE);

        if (gpiod_line_config_add_line_settings(line_cfg, ULOSTULO_PINNIT,
                                                ULOSTULO_MAARA, settings) == 0) {
            gpiod_request_config_set_consumer(req_cfg, "tilakone_ulostulot");
            ulostulot = gpiod_chip_request_lines(chip, req_cfg, line_cfg);
        }
    }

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

void vapauta_ulostulot(void) {
    if (ulostulot) {
        // sammutetaan kaikki ennen vapautusta
        for (size_t i = 0; i < ULOSTULO_MAARA; i++) {
            gpiod_line_request_set_value(ulostulot, ULOSTULO_PINNIT[i],
                                         GPIOD_LINE_VALUE_INACTIVE);
        }
        gpiod_line_request_release(ulostulot);
        ulostulot = NULL;
    }
}

// Lukee valitun ulostulopinnin tilan (0 tai 1). Palauttaa -1 virhetilanteessa.
int lue_gpio(unsigned int pinni) {
    if (!ulostulot) {
        return -1;
    }
    enum gpiod_line_value val = gpiod_line_request_get_value(ulostulot, pinni);
    if (val == GPIOD_LINE_VALUE_ERROR) {
        fprintf(stderr, "Virhe luettaessa pinniä %u\n", pinni);
        return -1;
    }
    return (val == GPIOD_LINE_VALUE_ACTIVE) ? 1 : 0;
}

// Asettaa valitulle ulostulopinnille arvon 0 tai 1. Palauttaa 0 onnistuessa, -1 virhetilanteessa.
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

static struct gpiod_line_config *luo_linja_asetukset(
    unsigned int pin_a, enum gpiod_line_direction dir_a, enum gpiod_line_value val_a,
    unsigned int pin_b, enum gpiod_line_direction dir_b, enum gpiod_line_value val_b
) {
    struct gpiod_line_config *cfg = gpiod_line_config_new();
    struct gpiod_line_settings *set_a = gpiod_line_settings_new();
    struct gpiod_line_settings *set_b = gpiod_line_settings_new();

    if (!cfg || !set_a || !set_b) {
        if (set_a) gpiod_line_settings_free(set_a);
        if (set_b) gpiod_line_settings_free(set_b);
        if (cfg) gpiod_line_config_free(cfg);
        return NULL;
    }

    gpiod_line_settings_set_direction(set_a, dir_a);
    if (dir_a == GPIOD_LINE_DIRECTION_OUTPUT) {
        gpiod_line_settings_set_output_value(set_a, val_a);
    }

    gpiod_line_settings_set_direction(set_b, dir_b);
    if (dir_b == GPIOD_LINE_DIRECTION_OUTPUT) {
        gpiod_line_settings_set_output_value(set_b, val_b);
    }

    gpiod_line_config_add_line_settings(cfg, &pin_a, 1, set_a);
    gpiod_line_config_add_line_settings(cfg, &pin_b, 1, set_b);

    gpiod_line_settings_free(set_a);
    gpiod_line_settings_free(set_b);

    return cfg;
}

// Alustaa potentiometrin pinnit ja skaalausrajat (0 = ok, -1 = virhe)
int alusta_potentiometri(struct Potentiometri *pot,
                         unsigned int pin_a, unsigned int pin_b,
                         unsigned long min_arvo, unsigned long max_arvo,
                         const char *kuluttaja) {
    pot->chip = NULL;
    pot->request = NULL;
    pot->purku_cfg = NULL;
    pot->lataus_cfg = NULL;
    pot->pin_a = pin_a;
    pot->pin_b = pin_b;
    pot->min_arvo = min_arvo;
    pot->max_arvo = max_arvo;

    pot->chip = gpiod_chip_open(CHIP_PATH);
    if (!pot->chip) {
        perror("Virhe avattaessa /dev/gpiochip0 potentiometrille");
        return -1;
    }

    pot->purku_cfg = luo_linja_asetukset(
        pin_a, GPIOD_LINE_DIRECTION_INPUT, GPIOD_LINE_VALUE_INACTIVE,
        pin_b, GPIOD_LINE_DIRECTION_OUTPUT, GPIOD_LINE_VALUE_INACTIVE
    );

    pot->lataus_cfg = luo_linja_asetukset(
        pin_a, GPIOD_LINE_DIRECTION_OUTPUT, GPIOD_LINE_VALUE_ACTIVE,
        pin_b, GPIOD_LINE_DIRECTION_INPUT, GPIOD_LINE_VALUE_INACTIVE
    );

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

    gpiod_request_config_set_consumer(req_cfg, kuluttaja);
    pot->request = gpiod_chip_request_lines(pot->chip, req_cfg, pot->purku_cfg);
    gpiod_request_config_free(req_cfg);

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

// Lukee potentiometrin askelvasteen. Palauttaa >= 0 onnistuessa, -1 aikakatkaisussa/virheessä.
long lue_potentiometri(struct Potentiometri *pot) {
    // 1. Purkuvaihe (4 ms)
    gpiod_line_request_reconfigure_lines(pot->request, pot->purku_cfg);
    usleep(4000);

    // 2. Latausajan mittaus aikakatkaisulla
    unsigned long laskuri = 0;
    gpiod_line_request_reconfigure_lines(pot->request, pot->lataus_cfg);

    while (gpiod_line_request_get_value(pot->request, pot->pin_b) == GPIOD_LINE_VALUE_INACTIVE) {
        laskuri++;
        if (laskuri >= POT_AIKAKATKAISU_MAX) {
            return -1; // Aikakatkaisu
        }
    }

    return (long)laskuri;
}

// Muuntaa raakalukeman prosenttiarvoksi välille 0 - 100 %. Palauttaa -1 virheessä.
int laske_prosentti(const struct Potentiometri *pot, long raaka_arvo) {
    if (raaka_arvo < 0 || pot->max_arvo <= pot->min_arvo) {
        return -1;
    }

    unsigned long arvo = (unsigned long)raaka_arvo;
    if (arvo <= pot->min_arvo) return 0;
    if (arvo >= pot->max_arvo) return 100;

    return (int)(((arvo - pot->min_arvo) * 100UL) / (pot->max_arvo - pot->min_arvo));
}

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

void laheta_JSON(int id, bool status, int value) {
    char json_reply[128];
    snprintf(json_reply, sizeof(json_reply),
             "{\"id\": %d, \"status\": %d, \"value\": %d}\n", id, status, value);
    send(client_fd, json_reply, strlen(json_reply), 0);
}

// ---------------------------------------------------------------
// Tilakone
// ---------------------------------------------------------------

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
            laheta_JSON(LINE_OFFSET_17, true, 1);
            laheta_JSON(POT1_PIN_A, true, akun_tila);
            if (tapahtuma == TAPAHTUMA_ODOTUS_PYORII) {
                printf("Teen odotustilan normitoimintaa...\n");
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
            sleep(3); 
            return TILA_KAYNNISSA;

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
            laheta_JSON(LINE_OFFSET_27, true, 1);
            kirjoita_gpio(25, 0);   // startti
            
            
            if (tapahtuma == TAPAHTUMA_KAYNNISSA_PYORII) {
                printf("Teen käynnissätilan normitoimintaa...\n");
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

            for (int i = 0; i < 5; i++) {
                kirjoita_gpio(26, 1);
                sleep(3);
                sammuta_polttoaineen_syotto();
                kirjoita_gpio(23, 0);
                kirjoita_gpio(27, 0);
                kirjoita_gpio(26, 0);

                //kirjoita_gpio(23, 1); //testi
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
                        break;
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

// Vapauttaa kaikki GPIO-resurssit
static void vapauta_kaikki(void) {
    vapauta_potentiometri(&pot1);
    vapauta_potentiometri(&pot2);
    vapauta_ulostulot();
}

// ---------------------------------------------------------------
// main
// ---------------------------------------------------------------
int main(void) {
    // Ohjelman alussa ollaan aina odotus tilassa
    tilakone_status = TILA_ODOTUS; // Alkutila

    // Raspberry Pi kuuntelee Windowsilta käyttäjän antamia käskyjä
    // Tässä asetetaan Raspberry Pi valmiiksi kuuntelua varten
    signal(SIGINT, handle_sigint); // Clean exit on Ctrl+C

    // Ulostulopinnit varataan kerran ja pidetään varattuna koko ajon ajan
    if (alusta_ulostulot() < 0) {
        return EXIT_FAILURE;
    }

    if (alusta_potentiometri(&pot1, POT1_PIN_A, POT1_PIN_B, POT1_MIN_ARVO, POT1_MAX_ARVO, "potentiometri_1") < 0) {
        vapauta_ulostulot();
        return EXIT_FAILURE;
    }

    if (alusta_potentiometri(&pot2, POT2_PIN_A, POT2_PIN_B, POT2_MIN_ARVO, POT2_MAX_ARVO, "potentiometri_2") < 0) {
        vapauta_potentiometri(&pot1);
        vapauta_ulostulot();
        return EXIT_FAILURE;
    }

    printf("Luetaan kahta potentiometriä (Pot1: GPIO %d/%d, Pot2: GPIO %d/%d). Lopeta Ctrl+C.\n\n",
           POT1_PIN_A, POT1_PIN_B, POT2_PIN_A, POT2_PIN_B);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        vapauta_kaikki();
        return EXIT_FAILURE;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    // Set server socket to non-blocking so accept() does not pause the loop
    fcntl(server_fd, F_SETFL, O_NONBLOCK);

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = INADDR_ANY,
        .sin_port = htons(PORT)
    };

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        vapauta_kaikki();
        return EXIT_FAILURE;
    }

    listen(server_fd, 3);
    printf("Running continuous loop and listening on port %d (Ctrl+C to stop)...\n", PORT);

    char buffer[32];

    // Ohjelma pyörittää ikiluuppia kuunnellen käskyjä
    // ja toteuttaen mittauksia
    while (running) {
        // 1. Accept new Windows client if none is connected
        if (client_fd < 0) {
            client_fd = accept(server_fd, NULL, NULL);
            if (client_fd >= 0) {
                fcntl(client_fd, F_SETFL, O_NONBLOCK);
                printf("Windows client connected!\n");
                //laheta_JSON(POT1_PIN_A, true, akun_tila);
            }
        }

        // 2. If connected, check if any command arrived without blocking
        if (client_fd >= 0) {
            memset(buffer, 0, sizeof(buffer));
            int bytes = read(client_fd, buffer, sizeof(buffer) - 1);

            if (bytes > 0) {
                // reagoi käyttäjän antamiin käskyihin ensin
                if (strncmp(buffer, "KAYNNISTYS", 10) == 0) {
                    printf("KAYNNISTYS\n");
                    tilakone_status = TILA_KAYNNISTYS;
                    tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_NULL);
                    //laheta_JSON(LINE_OFFSET_27, true, 1);
                }
                else if (strncmp(buffer, "SAMMUTUS", 8) == 0) {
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
                printf("Client disconnected. Waiting for new connection...\n");
                close(client_fd);
                client_fd = -1;
            }
        }

        // 3. Do any continuous background work here (e.g., blinking, sensor checks)
        // jos käskyjä ei ole, aja nykyistä tilaa
        if (tilakone_status == TILA_ODOTUS) {
            tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_ODOTUS_PYORII);
            kirjoita_gpio(17, 1);
            kirjoita_gpio(27, 0);
            kirjoita_gpio(22, 0);
            kirjoita_gpio(23, 0);
        }

        if (tilakone_status == TILA_KAYNNISSA) {
            tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_KAYNNISSA_PYORII);
            kirjoita_gpio(17, 0);
            kirjoita_gpio(27, 1);
            kirjoita_gpio(22, 1);
            kirjoita_gpio(23, 1);
        }

        if (tilakone_status == TILA_SAMMUTUS) {
            tilakone_status = paivita_tilakone(tilakone_status, TAPAHTUMA_SAMMUTUS);
            kirjoita_gpio(17, 0);
            kirjoita_gpio(27, 0);
            kirjoita_gpio(22, 0);
            kirjoita_gpio(23, 0);
        }

        // mittaukset ja toiminnot tehdään sekunnin välein
        ODOTA_SEKUNTI();
    }

    if (client_fd >= 0) {
        close(client_fd);
    }
    close(server_fd);
    vapauta_kaikki();

    return 0;
}
