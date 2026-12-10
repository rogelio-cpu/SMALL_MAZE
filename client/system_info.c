#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "system_info.h"

#ifdef _WIN32
#include <winsock2.h>
#include <iphlpapi.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#endif
#include <stdlib.h>
#include <stdio.h>

/* /sys/class/net/<interface>/address contient la MAC de l'interface (Linux) */
#ifndef _WIN32
static bool read_mac(const char *iface, char *out, size_t outn) {
    if (strchr(iface, '/') || strstr(iface, "..")) return false;
    char path[96], buf[64];
    snprintf(path, sizeof path, "/sys/class/net/%s/address", iface);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = false;
    if (fgets(buf, sizeof buf, f)) {
        buf[strcspn(buf, "\r\n")] = '\0';
        if (strlen(buf) == 17 && outn >= 18) {
            for (int i = 0; i < 17; i++) out[i] = (buf[i] >= 'a' && buf[i] <= 'f') ? (char)(buf[i] - 32) : buf[i];
            out[17] = '\0';
            ok = true;
        }
    }
    fclose(f);
    return ok;
}
#endif

bool sysinfo_collect(SystemInfo *s, int sock_fd) {
    memset(s, 0, sizeof *s);

#ifdef _WIN32
    struct sockaddr_in me;
    int ml = sizeof me;
    if (sock_fd < 0 || getsockname((SOCKET)sock_fd, (struct sockaddr *)&me, &ml) != 0 || me.sin_family != AF_INET)
        return false;
    if (!inet_ntop(AF_INET, &me.sin_addr, s->local_ip, sizeof s->local_ip)) return false;
    snprintf(s->os, sizeof s->os, "Windows");

    ULONG size = 0;
    GetAdaptersAddresses(AF_INET, 0, NULL, NULL, &size);
    IP_ADAPTER_ADDRESSES *list = malloc(size);
    if (!list) return false;
    if (GetAdaptersAddresses(AF_INET, 0, NULL, list, &size) != NO_ERROR) { free(list); return false; }
    for (IP_ADAPTER_ADDRESSES *a = list; a; a = a->Next) {
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
            struct sockaddr_in *sa = (struct sockaddr_in *)u->Address.lpSockaddr;
            if (sa->sin_family == AF_INET && sa->sin_addr.s_addr == me.sin_addr.s_addr && a->PhysicalAddressLength >= 6) {
                snprintf(s->iface, sizeof s->iface, "%ls", a->FriendlyName);
                snprintf(s->mac, sizeof s->mac, "%02X:%02X:%02X:%02X:%02X:%02X",
                         a->PhysicalAddress[0], a->PhysicalAddress[1], a->PhysicalAddress[2],
                         a->PhysicalAddress[3], a->PhysicalAddress[4], a->PhysicalAddress[5]);
                free(list);
                return true;
            }
        }
    }
    free(list);
    return false;
#else

    /* systeme : "Linux <version du noyau>", limite a 31 caracteres et aux caracteres que le
     * serveur accepte (lettres, chiffres, espace . - _ +) */
    struct utsname u;
    char tmp[160];
    if (uname(&u) == 0) snprintf(tmp, sizeof tmp, "%.40s %.100s", u.sysname, u.release);
    else                snprintf(tmp, sizeof tmp, "Inconnu");
    size_t k = 0;
    for (size_t i = 0; tmp[i] && k < sizeof s->os - 1; i++) {
        char ch = tmp[i];
        bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                  ch == ' ' || ch == '.' || ch == '-' || ch == '_' || ch == '+';
        s->os[k++] = ok ? ch : '_';
    }
    s->os[k] = '\0';

    /* 1. IP locale = adresse source de la connexion vers le serveur */
    struct sockaddr_in me;
    socklen_t ml = sizeof me;
    if (sock_fd < 0 || getsockname(sock_fd, (struct sockaddr *)&me, &ml) != 0 || me.sin_family != AF_INET) return false;
    if (!inet_ntop(AF_INET, &me.sin_addr, s->local_ip, sizeof s->local_ip)) { s->local_ip[0] = '\0'; return false; }

    /* 2. interface qui porte cette adresse */
    struct ifaddrs *list = NULL, *it;
    if (getifaddrs(&list) != 0) return false;
    for (it = list; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        const struct sockaddr_in *a = (const struct sockaddr_in *)it->ifa_addr;
        if (a->sin_addr.s_addr == me.sin_addr.s_addr) {
            snprintf(s->iface, sizeof s->iface, "%s", it->ifa_name);
            break;
        }
    }
    freeifaddrs(list);
    if (!s->iface[0]) return false;

    /* 3. MAC de cette interface */
    return read_mac(s->iface, s->mac, sizeof s->mac);
#endif
}
