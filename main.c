/*
 * ajustaip.c
 *
 * Corrige automaticamente o IP do servidor Firebird no Banco.ini dos caixas.
 * Funciona com as duas versoes do ERP:
 *   C:\Sistema\Banco.ini
 *   C:\MageLite\Banco.ini
 *
 * Fluxo, para cada Banco.ini:
 *   1. Le a chave IP (e PORT, se existir) da secao [BD].
 *   2. Se o IP for loopback (127.x.x.x) ou localhost, esta maquina e o
 *      servidor: nao faz nada.
 *   3. Testa se o IP gravado responde na porta do Firebird. Se sim, nada.
 *   4. Senao, varre a sub-rede local procurando quem tem a porta aberta.
 *   5. Achou exatamente um: reescreve so o valor do IP (o resto do arquivo
 *      fica intacto, incluindo USER/PASS) e guarda um Banco.ini.bak.
 *
 * Compilar (MinGW):
 *   gcc -O2 -Wall -static -o ajustaip.exe ajustaip.c -lws2_32 -liphlpapi
 *
 * Uso:
 *   ajustaip.exe                  (procura os Banco.ini das pastas padrao
 *                                  da lista DEFAULT_INIS abaixo e trata
 *                                  os que existirem)
 *   ajustaip.exe A.ini B.ini ...  (trata exatamente os arquivos informados)
 *
 * Codigos de saida (se houver varios arquivos, vale o ultimo erro):
 *   0 = tudo certo (nada a fazer ou IP corrigido)
 *   1 = erro (arquivo, rede, IP invalido)
 *   2 = mais de um servidor candidato (ambiguo, nao alterou nada)
 *   3 = nenhum servidor encontrado
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601     /* Windows 7+: necessario p/ GetTickCount64 */
#endif
#define WIN32_LEAN_AND_MEAN
#define FD_SETSIZE 512          /* precisa vir ANTES do winsock2.h */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <time.h>

#define DEFAULT_PORT       3050   /* usado quando o ini nao tem PORT */
#define CONNECT_TIMEOUT_MS 800    /* teste do IP que ja esta no ini  */
#define SCAN_TIMEOUT_MS    1500   /* varredura da sub-rede inteira   */
#define MAX_HOSTS          512
#define MAX_FOUND          16

/* Onde procurar quando o programa roda sem argumentos. Se a versao nova
 * guardar o ini com outro nome ou em outra pasta, e so ajustar aqui. */
static const char *DEFAULT_INIS[] = {
    "C:\\Sistema\\Banco.ini",
    "C:\\MageLite\\Banco.ini",
};
#define N_DEFAULT_INIS (sizeof DEFAULT_INIS / sizeof DEFAULT_INIS[0])

static char g_log_path[MAX_PATH];

/* ---------------------------------------------------------------- log */

static void log_msg(const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", t);

    printf("[%s] %s\n", stamp, msg);

    FILE *f = fopen(g_log_path, "a");
    if (f) {
        fprintf(f, "[%s] %s\n", stamp, msg);
        fclose(f);
    }
}

/* ------------------------------------------------------- utilitarios */

/* Diretorio do .exe, ja com a barra invertida no final. */
static void exe_dir(char *out, size_t size)
{
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)size);
    while (n > 0 && out[n - 1] != '\\')
        n--;
    out[n] = '\0';
}

/* Le o arquivo inteiro em binario (preserva CRLF). Quem chama da free(). */
static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }

    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }

    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    *len = got;
    return buf;
}

/* ------------------------------------------------------ parser do .ini */

/*
 * Procura uma chave (IP, PORT...) dentro da secao [BD]. Ignora
 * maiuscula/minuscula e espacos ao redor do '='. Devolve em *vstart e *vend
 * os offsets do VALOR dentro do buffer, para podermos trocar so ele.
 * As outras chaves (USER, PASS, Path...) nunca sao lidas nem alteradas.
 */
static int find_key_value(const char *buf, const char *key,
                          size_t *vstart, size_t *vend)
{
    size_t klen = strlen(key);
    int in_bd = 0;
    const char *p = buf;

    /* pula o BOM UTF-8, se existir */
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB &&
        (unsigned char)p[2] == 0xBF)
        p += 3;

    /*Trehco a seguir gerado 100% por IA*/
    while (*p) {
        const char *line = p;
        const char *eol = line;
        while (*eol && *eol != '\r' && *eol != '\n')
            eol++;

        const char *s = line;
        while (s < eol && (*s == ' ' || *s == '\t'))
            s++;

        if (s < eol && *s == '[') {
            const char *close = memchr(s, ']', (size_t)(eol - s));
            if (close) {
                size_t n = (size_t)(close - (s + 1));
                in_bd = (n == 2 && _strnicmp(s + 1, "BD", 2) == 0);
            }
        } else if (in_bd && s < eol && *s != ';' && *s != '#') {
            const char *eq = memchr(s, '=', (size_t)(eol - s));
            if (eq) {
                const char *k_end = eq;
                while (k_end > s && (k_end[-1] == ' ' || k_end[-1] == '\t'))
                    k_end--;

                if ((size_t)(k_end - s) == klen &&
                    _strnicmp(s, key, klen) == 0) {
                    const char *v = eq + 1;
                    while (v < eol && (*v == ' ' || *v == '\t'))
                        v++;
                    const char *ve = eol;
                    while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t'))
                        ve--;

                    *vstart = (size_t)(v - buf);
                    *vend = (size_t)(ve - buf);
                    return 1;
                }
            }
        }

        p = eol;
        while (*p == '\r' || *p == '\n')
            p++;
    }
    /*FIM GEN IA*/
    return 0;
}

/* --------------------------------------------------------------- rede */

static int add_found(uint32_t *found, int n, uint32_t ip)
{
    for (int i = 0; i < n; i++)
        if (found[i] == ip)
            return n;
    if (n < MAX_FOUND)
        found[n++] = ip;
    return n;
}


static int scan_hosts(const uint32_t *ips, int n, int port, int timeout_ms,
                      uint32_t *found)
{
    SOCKET socks[MAX_HOSTS];
    int nfound = 0;
    int pending = 0;
    fd_set wset, eset;

    FD_ZERO(&wset);
    FD_ZERO(&eset);

    if (n > MAX_HOSTS)
        n = MAX_HOSTS;

    for (int i = 0; i < n; i++) {
        socks[i] = INVALID_SOCKET;

        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET)
            continue;

        u_long nonblock = 1;
        ioctlsocket(s, FIONBIO, &nonblock);

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons((u_short)port);
        addr.sin_addr.s_addr = ips[i];

        int r = connect(s, (struct sockaddr *)&addr, sizeof addr);
        if (r == 0) {
            nfound = add_found(found, nfound, ips[i]);
            closesocket(s);
        } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
            socks[i] = s;
            FD_SET(s, &wset);
            FD_SET(s, &eset);
            pending++;
        } else {
            closesocket(s);
        }
    }

    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)timeout_ms;

    while (pending > 0) {
        ULONGLONG now = GetTickCount64();
        if (now >= deadline)
            break;

        DWORD left = (DWORD)(deadline - now);
        struct timeval tv;
        tv.tv_sec = (long)(left / 1000);
        tv.tv_usec = (long)((left % 1000) * 1000);

        fd_set w = wset;   /* select() modifica os conjuntos: usa copias */
        fd_set e = eset;

        int r = select(0, NULL, &w, &e, &tv);
        if (r <= 0)
            break;         /* estourou o tempo (0) ou deu erro (<0) */

        for (int i = 0; i < n; i++) {
            if (socks[i] == INVALID_SOCKET)
                continue;

            int done = 0;
            if (FD_ISSET(socks[i], &w)) {
                int err = 0;
                int len = (int)sizeof err;
                getsockopt(socks[i], SOL_SOCKET, SO_ERROR, (char *)&err, &len);
                if (err == 0)
                    nfound = add_found(found, nfound, ips[i]);
                done = 1;
            } else if (FD_ISSET(socks[i], &e)) {
                done = 1;  /* conexao recusada */
            }

            if (done) {
                FD_CLR(socks[i], &wset);
                FD_CLR(socks[i], &eset);
                closesocket(socks[i]);
                socks[i] = INVALID_SOCKET;
                pending--;
            }
        }
    }

    for (int i = 0; i < n; i++)
        if (socks[i] != INVALID_SOCKET)
            closesocket(socks[i]);

    return nfound;
}

/*
 * Monta a lista de IPs a testar: para cada placa de rede, todos os hosts
 * da sub-rede dela (menos o proprio IP). Se a mascara for maior que /24,
 * limita a varredura ao /24 do proprio IP para nao demorar.
 */
static int build_candidates(uint32_t *out, int max)
{
    ULONG size = 0;
    GetAdaptersInfo(NULL, &size);
    if (size == 0)
        return 0;

    IP_ADAPTER_INFO *info = malloc(size);
    if (!info)
        return 0;

    int n = 0;
    if (GetAdaptersInfo(info, &size) == NO_ERROR) {
        for (IP_ADAPTER_INFO *a = info; a; a = a->Next) {
            for (IP_ADDR_STRING *ad = &a->IpAddressList; ad; ad = ad->Next) {
                uint32_t ip = ntohl(inet_addr(ad->IpAddress.String));
                uint32_t mask = ntohl(inet_addr(ad->IpMask.String));

                if (ip == 0 || (ip >> 24) == 127 || (ip >> 16) == 0xA9FE)
                    continue;   /* sem IP, loopback ou 169.254.x.x */

                if (mask < 0xFFFFFF00u)
                    mask = 0xFFFFFF00u;

                uint32_t net = ip & mask;
                uint32_t bcast = net | ~mask;

                for (uint32_t h = net + 1; h < bcast && n < max; h++) {
                    if (h == ip)
                        continue;
                    out[n++] = htonl(h);
                }
            }
        }
    }

    free(info);
    return n;
}

/* ------------------------------------------------- tratamento de um ini */

static int process_ini(const char *ini_path)
{
    char *buf = NULL;
    size_t len = 0, vs = 0, ve = 0, ps = 0, pe = 0;
    char cur[64];
    char portbuf[16];
    int port = DEFAULT_PORT;
    int rc = 1;
    uint32_t cur_ip;
    uint32_t found[MAX_FOUND];
    uint32_t cands[MAX_HOSTS];
    int nc, nf;

    buf = read_file(ini_path, &len);
    if (!buf) {
        log_msg("Nao consegui ler %s", ini_path);
        return 1;
    }

    if (!find_key_value(buf, "IP", &vs, &ve)) {
        log_msg("[%s] Chave IP nao encontrada na secao [BD]", ini_path);
        goto fim;
    }

    size_t vl = ve - vs;
    if (vl == 0 || vl >= sizeof cur) {
        log_msg("[%s] Valor de IP vazio ou grande demais", ini_path);
        goto fim;
    }
    memcpy(cur, buf + vs, vl);
    cur[vl] = '\0';

    /* Esta maquina e o servidor: o IP e dela mesma, nao ha o que corrigir. */
    if (strncmp(cur, "127.", 4) == 0 || _stricmp(cur, "localhost") == 0) {
        rc = 0;
        goto fim;
    }

    /* Porta: usa a do ini (versao nova tem PORT=3050); senao, o padrao. */
    if (find_key_value(buf, "PORT", &ps, &pe)) {
        size_t pl = pe - ps;
        if (pl > 0 && pl < sizeof portbuf) {
            memcpy(portbuf, buf + ps, pl);
            portbuf[pl] = '\0';
            int p = atoi(portbuf);
            if (p >= 1 && p <= 65535)
                port = p;
        }
    }

    cur_ip = inet_addr(cur);
    if (cur_ip == INADDR_NONE) {
        log_msg("[%s] IP atual invalido (ou e um nome de maquina): '%s'",
                ini_path, cur);
        goto fim;
    }

    
    if (scan_hosts(&cur_ip, 1, port, CONNECT_TIMEOUT_MS, found) == 1) {
        rc = 0;
        goto fim;
    }

    /* Nao respondeu: varre a sub-rede. */
    nc = build_candidates(cands, MAX_HOSTS);
    if (nc == 0) {
        log_msg("[%s] Sem rede disponivel, nada a fazer", ini_path);
        goto fim;
    }

    nf = scan_hosts(cands, nc, port, SCAN_TIMEOUT_MS, found);

    if (nf == 0) {
        log_msg("[%s] IP %s nao responde e nenhum servidor foi achado na "
                "porta %d", ini_path, cur, port);
        rc = 3;
        goto fim;
    }

    if (nf > 1) {
        log_msg("[%s] IP %s nao responde e ha %d candidatos; nao alterei "
                "nada:", ini_path, cur, nf);
        for (int i = 0; i < nf; i++) {
            struct in_addr ia;
            ia.s_addr = found[i];
            log_msg("  candidato: %s", inet_ntoa(ia));
        }
        rc = 2;
        goto fim;
    }

    /* Exatamente um servidor: reescreve so o valor do IP. */
    {
        struct in_addr ia;
        ia.s_addr = found[0];
        char newip[16];
        snprintf(newip, sizeof newip, "%s", inet_ntoa(ia));

        char bak[MAX_PATH + 8];
        char tmp[MAX_PATH + 8];
        snprintf(bak, sizeof bak, "%s.bak", ini_path);
        snprintf(tmp, sizeof tmp, "%s.tmp", ini_path);

        CopyFileA(ini_path, bak, FALSE);

        FILE *f = fopen(tmp, "wb");
        if (!f) {
            log_msg("[%s] Nao consegui criar %s (sem permissao de escrita?)",
                    ini_path, tmp);
            goto fim;
        }
        fwrite(buf, 1, vs, f);                  /* tudo antes do valor   */
        fputs(newip, f);                        /* valor novo            */
        fwrite(buf + ve, 1, len - ve, f);       /* tudo depois do valor  */
        fclose(f);

        /* Troca o arquivo de uma vez: nunca fica um ini pela metade. */
        if (!MoveFileExA(tmp, ini_path, MOVEFILE_REPLACE_EXISTING)) {
            log_msg("[%s] Nao consegui substituir o arquivo (erro %lu). "
                    "O ERP esta com ele aberto?", ini_path, GetLastError());
            DeleteFileA(tmp);
            goto fim;
        }

        log_msg("[%s] IP do servidor corrigido: %s -> %s", ini_path, cur,
                newip);
        rc = 0;
    }

fim:
    free(buf);
    return rc;
}

/* --------------------------------------------------------------- main */

int main(int argc, char **argv)
{
    char dir[MAX_PATH];
    int rc = 0;

    exe_dir(dir, sizeof dir);
    snprintf(g_log_path, sizeof g_log_path, "%sajustaip.log", dir);

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        log_msg("Falha ao iniciar Winsock");
        return 1;
    }

    if (argc > 1) {
        /* Arquivos informados na linha de comando: trata todos. */
        for (int i = 1; i < argc; i++) {
            int r = process_ini(argv[i]);
            if (r != 0)
                rc = r;
        }
    } else {
        /* Sem argumentos: trata os das pastas padrao que existirem.
         * Um cliente normalmente tem so uma das versoes instalada, entao
         * arquivo ausente aqui nao e erro. */
        int tratados = 0;
        for (size_t i = 0; i < N_DEFAULT_INIS; i++) {
            if (GetFileAttributesA(DEFAULT_INIS[i]) == INVALID_FILE_ATTRIBUTES)
                continue;
            tratados++;
            int r = process_ini(DEFAULT_INIS[i]);
            if (r != 0)
                rc = r;
        }
        if (tratados == 0) {
            log_msg("Nenhum Banco.ini encontrado nas pastas padrao");
            rc = 1;
        }
    }

    WSACleanup();
    return rc;
}