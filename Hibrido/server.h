#ifndef SERVER_H_
#define SERVER_H_

#include <errno.h>
#include <netinet/in.h>
#include <openssl/sha.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>

#define HASH_SIZE 32
#define PAYLOAD_SIZE 1400 // keeps UDP datagram lwoer than 1500-byte Ethernet MTU
#define WINDOW_SIZE 64
#define UDP_BUF_SIZE (2 * 1024 * 1024)

struct file_info {
    int32_t size;
    char name[256];
    unsigned char sha256_hash[HASH_SIZE];
};

struct udp_packet {
    int32_t seq;
    int32_t data_size;
    char data[PAYLOAD_SIZE];
};

struct ack_packet {
    int32_t missing_count;         // 0 is an entire window received correctly
    int32_t missing_seqs[WINDOW_SIZE];
};

// extract IPv4 or IPv6 address pointer from a generic sockaddr
static inline void *get_in_addr(struct sockaddr *sa)
{
    if (sa->sa_family == AF_INET) {
        return &(((struct sockaddr_in *)sa)->sin_addr);
    }
    return &(((struct sockaddr_in6 *)sa)->sin6_addr);
}

// handle partial send() calls on TCP stream sockets
static inline int sendall(int s, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t total = 0;
    size_t bytesleft = len;

    while (total < len) {
        ssize_t n = send(s, p + total, bytesleft, 0);
        if (n == -1) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += (size_t)n;
        bytesleft -= (size_t)n;
    }
    return 0;
}

// handle partial recv() calls on TCP stream sockets
static inline int recvall(int s, void *buf, size_t len)
{
    char *p = (char *)buf;
    size_t total = 0;
    size_t bytesleft = len;

    while (total < len) {
        ssize_t n = recv(s, p + total, bytesleft, 0);
        if (n == -1) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1; // remote closed connection
        total += (size_t)n;
        bytesleft -= (size_t)n;
    }
    return 0;
}

static inline void printHex(const unsigned char *hash)
{
    printf("Hash: ");
    for (int i = 0; i < HASH_SIZE; i++) {
        printf("%02x", hash[i]);
    }
    printf("\n");
}

static inline void compareHash(const unsigned char *hash1, const unsigned char *hash2)
{
    if (memcmp(hash1, hash2, HASH_SIZE) != 0) {
        printf("Hashes no coinciden\n\n");
        return;
    }
    printf("Hashes coinciden\n\n");
}

static inline void calculate_sha256(const unsigned char *data, size_t data_len,
                                    unsigned char *sha256_hash)
{
    SHA256_CTX context;
    SHA256_Init(&context);
    SHA256_Update(&context, data, data_len);
    SHA256_Final(sha256_hash, &context);
}

#endif
