#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <openssl/sha.h>
#include "server.h"

#define PAYLOAD_SIZE 1400   // Keeps UDP datagram < 1500-byte Ethernet MTU (§8)
#define WINDOW_SIZE 64      // Fixed-window Selective Repeat burst size

int main(int argc, char *argv[])
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s hostname port file\n", argv[0]);
        exit(1);
    }

    const char *hostname = argv[1];
    const char *port = argv[2];
    const char *filepath = argv[3];

    // reead file and compute hash
    FILE *file = fopen(filepath, "rb");
    if (file == NULL) {
        perror("fopen");
        exit(1);
    }

    struct file_info file_info;
    memset(&file_info, 0, sizeof file_info);

    fseek(file, 0, SEEK_END);
    int32_t file_size = (int32_t)ftell(file);
    fseek(file, 0, SEEK_SET);

    strncpy(file_info.name, filepath, sizeof(file_info.name) - 1);
    file_info.name[sizeof(file_info.name) - 1] = '\0';

    char *buffer = malloc((size_t)file_size);
    if (buffer == NULL) {
        perror("malloc");
        fclose(file);
        exit(1);
    }

    if (fread(buffer, 1, (size_t)file_size, file) != (size_t)file_size) {
        fprintf(stderr, "Error reading file\n");
        free(buffer);
        fclose(file);
        exit(1);
    }
    fclose(file);

    calculate_sha256((unsigned char *)buffer, (size_t)file_size, file_info.sha256_hash);
    printf("Enviar archivo %s, tamaño %d bytes\n", file_info.name, file_size);
    printHex(file_info.sha256_hash);

    // connect TCP control socket
    struct addrinfo hints, *servinfo, *p;
    int sockfd = -1, udp_sockfd = -1;
    int rv;
    char s[INET6_ADDRSTRLEN];

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;  // TCP

    if ((rv = getaddrinfo(hostname, port, &hints, &servinfo)) != 0) {
        fprintf(stderr, "getaddrinfo (TCP): %s\n", gai_strerror(rv));
        free(buffer);
        return 1;
    }

    for (p = servinfo; p != NULL; p = p->ai_next) {
        if ((sockfd = socket(p->ai_family, p->ai_socktype, p->ai_protocol)) == -1) {
            perror("client: tcp socket");
            continue;
        }

        if (connect(sockfd, p->ai_addr, p->ai_addrlen) == -1) {
            close(sockfd);
            perror("client: connect");
            continue;
        }
        break;
    }

    if (p == NULL) {
        fprintf(stderr, "client: failed to connect\n");
        freeaddrinfo(servinfo);
        free(buffer);
        return 2;
    }

    inet_ntop(p->ai_family, get_in_addr((struct sockaddr *)p->ai_addr), s, sizeof s);
    printf("client: connected to %s\n", s);
    freeaddrinfo(servinfo);

    // disagle Nagle's algorithm like in the server for lower latency
    int yes = 1;
    setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);

    // create UDP data socket
    struct addrinfo udp_hints, *udp_info, *up;
    memset(&udp_hints, 0, sizeof udp_hints);
    udp_hints.ai_family = AF_INET;
    udp_hints.ai_socktype = SOCK_DGRAM;

    if ((rv = getaddrinfo(hostname, port, &udp_hints, &udp_info)) != 0) {
        fprintf(stderr, "getaddrinfo (UDP): %s\n", gai_strerror(rv));
        close(sockfd);
        free(buffer);
        return 1;
    }

    for (up = udp_info; up != NULL; up = up->ai_next) {
        if ((udp_sockfd = socket(up->ai_family, up->ai_socktype, up->ai_protocol)) == -1) {
            perror("client: udp socket");
            continue;
        }
        break;
    }

    if (up == NULL) {
        fprintf(stderr, "client: failed to create UDP socket\n");
        freeaddrinfo(udp_info);
        close(sockfd);
        free(buffer);
        return 2;
    }

    // create 2 MB socket buffer
    int sndbuf = 2 * 1024 * 1024;
    setsockopt(udp_sockfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);

    // START TIMING
    struct timespec begin, end;
    clock_gettime(CLOCK_MONOTONIC, &begin);

    // send metadata over TCP and wait for "OK"
    file_info.size = (int32_t)htonl((uint32_t)file_size);
    if (sendall(sockfd, &file_info, sizeof file_info) == -1) {
        perror("sendall file_info");
        exit(1);
    }

    char ok_ack[2];
    if (recvall(sockfd, ok_ack, 2) == -1) {
        perror("recvall OK");
        exit(1);
    }

    // stream the data through the UDP socket in fixed windows, controlled by TCP ACK/NACK reports
    int total_packets = (file_size + PAYLOAD_SIZE - 1) / PAYLOAD_SIZE;
    int current_window_start = 0;

    while (current_window_start < total_packets) {
        int packets_in_window = total_packets - current_window_start;
        if (packets_in_window > WINDOW_SIZE) packets_in_window = WINDOW_SIZE;

        int *acked = calloc((size_t)packets_in_window, sizeof(int));
        int window_complete = 0;

        while (!window_complete) {
            for (int i = 0; i < packets_in_window; i++) {
                if (!acked[i]) {
                    struct udp_packet pkt;
                    int32_t seq = current_window_start + i;
                    int offset = seq * PAYLOAD_SIZE;
                    int32_t data_size = (offset + PAYLOAD_SIZE > file_size)
                                            ? (file_size - offset)
                                            : PAYLOAD_SIZE;

                    pkt.seq = (int32_t)htonl((uint32_t)seq);
                    pkt.data_size = (int32_t)htonl((uint32_t)data_size);
                    memcpy(pkt.data, buffer + offset, (size_t)data_size);

                    size_t pkt_len = offsetof(struct udp_packet, data) + (size_t)data_size;
                    if (sendto(udp_sockfd, &pkt, pkt_len, 0,
                               up->ai_addr, up->ai_addrlen) == -1) {
                        perror("client: sendto");
                    }
                }
            }

            // wait for TCP ACK/NACK report for this window
            struct ack_packet ack_report;
            if (recvall(sockfd, &ack_report, sizeof ack_report) == -1) {
                perror("recvall ack_report");
                exit(1);
            }

            int32_t missing_count = (int32_t)ntohl((uint32_t)ack_report.missing_count);
            if (missing_count == 0) {
                window_complete = 1;
            } else {
                for (int i = 0; i < packets_in_window; i++) acked[i] = 1;
                for (int m = 0; m < missing_count && m < WINDOW_SIZE; m++) {
                    int32_t missing_seq = (int32_t)ntohl((uint32_t)ack_report.missing_seqs[m]);
                    int missing_idx = missing_seq - current_window_start;
                    if (missing_idx >= 0 && missing_idx < packets_in_window) {
                        acked[missing_idx] = 0; // Mark for selective retransmission
                    }
                }
            }
        }

        free(acked);
        current_window_start += packets_in_window;
    }

    //  final confirmation over TCP, and be done
    char response[256];
    ssize_t numbytes = recv(sockfd, response, sizeof(response) - 1, 0);
    if (numbytes > 0) response[numbytes] = '\0';
    else response[0] = '\0';

    close(sockfd);
    close(udp_sockfd);

    clock_gettime(CLOCK_MONOTONIC, &end);
    double time_spent = (end.tv_sec - begin.tv_sec) + (end.tv_nsec - begin.tv_nsec) / 1e9;

    printf("Tiempo transcurrido por conexión: %f seg\n", time_spent);
    printf("%s\n", response);

    freeaddrinfo(udp_info);
    free(buffer);
    return 0;
}
