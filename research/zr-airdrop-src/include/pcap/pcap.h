#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#define PCAP_ERRBUF_SIZE 256
#define DLT_IEEE802_11_RADIO 127
struct pcap_pkthdr {
    struct timeval ts;
    uint32_t caplen;
    uint32_t len;
};
typedef struct pcap_zr pcap_t;
typedef void pcap_dumper_t;
typedef void (*pcap_handler)(unsigned char *user, const struct pcap_pkthdr *h, const unsigned char *bytes);
int pcap_dispatch(pcap_t *p, int cnt, pcap_handler callback, unsigned char *user);
void pcap_close(pcap_t *p);
static inline pcap_t *pcap_open_dead(int linktype, int snaplen) { (void)linktype; (void)snaplen; return NULL; }
static inline pcap_dumper_t *pcap_dump_open_append(pcap_t *p, const char *f) { (void)p; (void)f; return NULL; }
static inline void pcap_dump(unsigned char *u, const struct pcap_pkthdr *h, const unsigned char *b) { (void)u; (void)h; (void)b; }
static inline void pcap_dump_close(pcap_dumper_t *d) { (void)d; }
