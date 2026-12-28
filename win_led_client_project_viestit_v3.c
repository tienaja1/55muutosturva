// Windows-asiakas Raspberry Pi -palvelimelle (non-blocking)
// Käännös (MinGW): gcc windows_asiakas.c -o windows_asiakas -lws2_32
// Käännös (MSVC):  cl windows_asiakas.c   (pragma linkittää ws2_32.lib)

#include <winsock2.h>
#include <ws2tcpip.h>
#include <conio.h>          // _kbhit, _getch: näppäimistön luku ilman blokkausta
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>

#pragma comment(lib, "ws2_32.lib")

#define PORT 8080
#define KOMENTO_MAX 31
#define VASTAANOTTO_MAX 512

typedef struct {
    int status;
    int value;
    int id;
} ViestiData;

void tulosta_json_viesti(const char *json_viesti);
bool hae_int(const char *json, const char *avain, int *tulos);
bool hae_bool(const char *json, const char *avain, bool *tulos);

void tulosta_json_viesti(const char *json_viesti) {
    printf("%s\n", json_viesti);

    ViestiData data = {0};
    bool ok_id = hae_int(json_viesti, "id", &data.id);
    bool ok_value = hae_int(json_viesti, "value", &data.value);
    bool ok_status = hae_int(json_viesti, "status", &data.status);

    if (ok_id && ok_value && ok_status) {
        printf("Purku onnistui!\n");
        printf("ID: %d\n", data.id);
        printf("Status: %s\n", data.status ? "true" : "false");
        printf("Value: %d\n", data.value);
    } else {
        printf("Virhe JSON-viestin purkamisessa.\n");
    }

    switch (data.id) {
    case 17:
        printf("odotustilassa ja virrat paalla\n");
        break;
    case 18:
        printf("akun tila on %d %%\n", data.value);
        break;
    case 22:
        if (data.value==1){
            printf("polttoaineen syotto on paalla\n");}
        else{
            printf("polttoaineen syotto ei ole  paalla\n");}   
        break;
    case 23:
        if (data.value==1){
            printf("virran syotto on paalla\n");}
        else{
            printf("virran syotto ei ole  paalla\n");}     
        break;
    case 27:
        printf("kaynnissatilassa\n");
        break;
    case 5:
        printf("polttoaineen maara on  %d %%\n", data.value);
        break;
    }
}

// Apufunktio kokonaisluvun lukemiseen avaimen perusteella
bool hae_int(const char *json, const char *avain, int *tulos) {
    char hakusana[64];
    snprintf(hakusana, sizeof(hakusana), "\"%s\"", avain);

    // Etsitään avain merkkijonosta
    const char *pos = strstr(json, hakusana);
    if (!pos) return false;

    // Siirrytään kaksoispisteen yli
    pos = strchr(pos + strlen(hakusana), ':');
    if (!pos) return false;
    pos++; // Ohitetaan ':'

    // strtol ohittaa automaattisesti välilyönnit ennen numeroa
    char *loppu;
    *tulos = (int)strtol(pos, &loppu, 10);

    return (pos != loppu); // Palauttaa true, jos luku löytyi
}

// Apufunktio totuusarvon (boolean) lukemiseen
bool hae_bool(const char *json, const char *avain, bool *tulos) {
    char hakusana[64];
    snprintf(hakusana, sizeof(hakusana), "\"%s\"", avain);

    const char *pos = strstr(json, hakusana);
    if (!pos) return false;

    pos = strchr(pos + strlen(hakusana), ':');
    if (!pos) return false;
    pos++;

    // Ohitetaan mahdolliset välilyönnit ja rivinvaihdot
    while (*pos == ' ' || *pos == '\t' || *pos == '\n' || *pos == '\r') {
        pos++;
    }

    if (strncmp(pos, "true", 4) == 0) {
        *tulos = true;
        return true;
    } else if (strncmp(pos, "false", 5) == 0) {
        *tulos = false;
        return true;
    }

    return false;
}

// Tyhjentää rivin ja piirtää kehotteen sekä jo kirjoitetun komennon uudelleen.
// Tarvitaan, koska Pi:ltä voi tulla viesti kesken kirjoittamisen.
static void piirra_kehote(const char *komento) {
    printf("\r%*s\r> %s", 60, "", komento);
    fflush(stdout);
}

int main(void) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("WSAStartup epaonnistui.\n");
        return 1;
    }

    char ip[64];
    printf("Enter Raspberry Pi IP address: ");
    if (scanf("%63s", ip) != 1) {
        WSACleanup();
        return 1;
    }

    SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == INVALID_SOCKET) {
        printf("Socketin luonti epaonnistui.\n");
        WSACleanup();
        return 1;
    }

    struct sockaddr_in server = { .sin_family = AF_INET, .sin_port = htons(PORT) };
    inet_pton(AF_INET, ip, &server.sin_addr);

    // Yhteys otetaan blokkaavasti, ja vasta onnistumisen jälkeen socket
    // vaihdetaan non-blocking-tilaan.
    if (connect(sock, (struct sockaddr *)&server, sizeof(server)) == SOCKET_ERROR) {
        printf("Connection failed.\n");
        closesocket(sock);
        WSACleanup();
        return 1;
    }

    u_long ei_blokkaava = 1;
    if (ioctlsocket(sock, FIONBIO, &ei_blokkaava) == SOCKET_ERROR) {
        printf("Non-blocking-tilan asetus epaonnistui.\n");
        closesocket(sock);
        WSACleanup();
        return 1;
    }

    // Näppäimistöltä kerätty komento (rivi rakennetaan merkki kerrallaan)
    char komento[KOMENTO_MAX + 1] = {0};
    int komento_pituus = 0;

    // Pi:ltä tulleet tavut kerätään tänne, kunnes kokonainen rivi on saatu
    char vastaanotto[VASTAANOTTO_MAX];
    int vastaanotto_pituus = 0;

    bool lopeta = false;

    printf("Connected! Komennot: KAYNNISTYS, SAMMUTUS tai EXIT\n");
    piirra_kehote(komento);

    while (!lopeta) {
        // 1. Näppäimistö: luetaan vain, jos jokin näppäin on painettu
        while (_kbhit()) {
            int ch = _getch();

            if (ch == '\r' || ch == '\n') {
                printf("\n");
                if (komento_pituus > 0) {
                    if (strcmp(komento, "EXIT") == 0) {
                        lopeta = true;
                    } else if (send(sock, komento, (int)strlen(komento), 0) == SOCKET_ERROR) {
                        printf("Lahetys epaonnistui (virhe %d).\n", WSAGetLastError());
                        lopeta = true;
                    }
                }
                komento[0] = '\0';
                komento_pituus = 0;
                if (lopeta) break;
                piirra_kehote(komento);
            }
            else if (ch == 8) {                         // Backspace
                if (komento_pituus > 0) {
                    komento[--komento_pituus] = '\0';
                    piirra_kehote(komento);
                }
            }
            else if (ch == 0 || ch == 224) {            // nuolinäppäimet yms.
                (void)_getch();                         // ohitetaan toinen tavu
            }
            else if (ch >= 32 && ch < 127 && komento_pituus < KOMENTO_MAX) {
                komento[komento_pituus++] = (char)ch;
                komento[komento_pituus] = '\0';
                putchar(ch);
                fflush(stdout);
            }
        }
        if (lopeta) break;

        // 2. Verkko: recv palaa heti, vaikka dataa ei olisi
        int tilaa = VASTAANOTTO_MAX - vastaanotto_pituus - 1;
        if (tilaa <= 0) {
            // puskuri täynnä ilman rivinvaihtoa: hylätään vanha sisältö
            vastaanotto_pituus = 0;
            tilaa = VASTAANOTTO_MAX - 1;
        }

        int bytes = recv(sock, vastaanotto + vastaanotto_pituus, tilaa, 0);

        if (bytes > 0) {
            vastaanotto_pituus += bytes;

            // Käsitellään kaikki kokonaiset rivit (palvelin päättää JSONin '\n'-merkkiin)
            char *rivin_alku = vastaanotto;
            char *rivin_loppu;
            while ((rivin_loppu = memchr(rivin_alku, '\n',
                        vastaanotto + vastaanotto_pituus - rivin_alku)) != NULL) {
                *rivin_loppu = '\0';
                if (*rivin_alku != '\0') {
                    printf("\r%*s\r", 60, "");          // tyhjennetään kehoterivi
                    tulosta_json_viesti(rivin_alku);
                    piirra_kehote(komento);
                }
                rivin_alku = rivin_loppu + 1;
            }

            // Keskeneräinen rivi siirretään puskurin alkuun odottamaan loppuaan
            int jaljella = (int)(vastaanotto + vastaanotto_pituus - rivin_alku);
            memmove(vastaanotto, rivin_alku, jaljella);
            vastaanotto_pituus = jaljella;
        }
        else if (bytes == 0) {
            printf("\nDisconnected from Raspberry Pi.\n");
            break;
        }
        else {
            int virhe = WSAGetLastError();
            if (virhe != WSAEWOULDBLOCK) {
                printf("\nrecv epaonnistui (virhe %d).\n", virhe);
                break;
            }
            // WSAEWOULDBLOCK: dataa ei ole juuri nyt, jatketaan silmukkaa
        }

        // 3. Lyhyt tauko, ettei silmukka käytä koko suoritinta
        Sleep(10);
    }

    closesocket(sock);
    WSACleanup();
    return 0;
}
