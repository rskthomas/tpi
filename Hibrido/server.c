#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <openssl/sha.h>
#include "server.h"

#define BACKLOG 10          // ammount of pendingconnections
#define BUFFER_SIZE 10000000
#define PAYLOAD_SIZE 1400   // payload size under ethernet MTU which is 1500 to avoid fragmentaito
#define WINDOW_SIZE 64

// bind socket wit getaddrinfo()
int create_and_bind_socket(const char *port, int socktype)
{
    struct addrinfo hints, *servinfo, *p;
    int sockfd = -1;
    int yes = 1;
    int rv;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;      // force IPv4
    hints.ai_socktype = socktype;   // SOCK_STREAM (TCP) or SOCK_DGRAM (UDP)
    hints.ai_flags = AI_PASSIVE;

    if ((rv = getaddrinfo(NULL, port, &hints, &servinfo)) != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rv));
        exit(1);
    }

    // loop through all results and bind to the first one that works
    for (p = servinfo; p != NULL; p = p->ai_next) {
        if ((sockfd = socket(p->ai_family, p->ai_socktype, p->ai_protocol)) == -1) {
            perror("server: socket");
            continue;
        }

        // lose the pesky "Address already in use" error message
        if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(int)) == -1) {
            perror("setsockopt SO_REUSEADDR");
            close(sockfd);
            exit(1);
        }

        if (bind(sockfd, p->ai_addr, p->ai_addrlen) == -1) {
            close(sockfd);
            perror("server: bind");
            continue;
        }

        break; //all's good
    }

    freeaddrinfo(servinfo);

    if (p == NULL) {
        fprintf(stderr, "server: failed to bind %s socket\n",
                socktype == SOCK_STREAM ? "TCP" : "UDP");
        exit(1);
    }

    return sockfd;
}

int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s port\n", argv[0]);
        exit(1);
    }

    const char *port = argv[1];
    int sockfd, udp_sockfd, new_fd;
    struct sockaddr_storage their_addr;
    socklen_t sin_size;
    char s[INET6_ADDRSTRLEN];
    int yes = 1;

    sockfd = create_and_bind_socket(port, SOCK_STREAM);
    udp_sockfd = create_and_bind_socket(port, SOCK_DGRAM);

    // enlarge UDP buffer to absorb bursts without kernel drops
    int rcvbuf = 2 * 1024 * 1024;
    if (setsockopt(udp_sockfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf) == -1) {
        perror("setsockopt SO_RCVBUF");
    }

    // set UDP receive timeout
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 50000;

    if (setsockopt(udp_sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == -1) {
        perror("setsockopt SO_RCVTIMEO");
        exit(1);
    }

    // start listening on TCP
    if (listen(sockfd, BACKLOG) == -1) {
        perror("listen");
        exit(1);
    }

    // allocate file buffer once
    char *buffer = malloc(BUFFER_SIZE);
    if (buffer == NULL) {
        perror("malloc");
        exit(1);
    }

    printf("server: waiting for connections on port %s...\n", port);

    while (1) {
        sin_size = sizeof their_addr;
        new_fd = accept(sockfd, (struct sockaddr *)&their_addr, &sin_size);
        if (new_fd == -1) {
            perror("accept");
            continue;
        }

        // Convert peer IP to printable string (§3.4, §6.1)
        inet_ntop(their_addr.ss_family,
                  get_in_addr((struct sockaddr *)&their_addr),
                  s, sizeof s);
        printf("server: got connection from %s\n", s);

        // disable Nagle's algorithm (https://stackoverflow.com/questions/17258445/will-disabling-nagles-algorithm-improve-performance)
        setsockopt(new_fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);

        // receive metadata over TCP
        struct file_info file_info;
        memset(&file_info, 0, sizeof file_info);
        if (recvall(new_fd, &file_info, sizeof file_info) == -1) {
            perror("recvall file_info");
            close(new_fd);
            continue;
        }

        // byte-order conversion conversion as extra safety
        int32_t file_size = (int32_t)ntohl((uint32_t)file_info.size);
        file_info.name[sizeof(file_info.name) - 1] = '\0';

        if (file_size <= 0 || file_size > BUFFER_SIZE) {
            fprintf(stderr, "server: invalid file size %d\n", file_size);
            close(new_fd);
            continue;
        }

        printf("Recibiendo archivo %s, tamaño %d bytes\n", file_info.name, file_size);
        printHex(file_info.sha256_hash);

        // drain any possible UDP datagrams from previous transfers
        struct udp_packet dummy;
        while (recvfrom(udp_sockfd, &dummy, sizeof dummy, MSG_DONTWAIT, NULL, NULL) > 0) {}

        // signal client via TCP that server is ready for UDP bursts
        if (sendall(new_fd, "OK", 2) == -1) {
            perror("sendall OK");
            close(new_fd);
            continue;
        }

        // receive file data using fixed sized windows
        int total_packets = (file_size + PAYLOAD_SIZE - 1) / PAYLOAD_SIZE;
        int current_window_start = 0;
        int transfer_ok = 1;

        while (current_window_start < total_packets && transfer_ok) {
            int packets_in_window = total_packets - current_window_start;
            if (packets_in_window > WINDOW_SIZE) packets_in_window = WINDOW_SIZE;

            int *received = calloc((size_t)packets_in_window, sizeof(int));
            int packets_received = 0;

            // iterate current window until all packets in it arrive
            while (packets_received < packets_in_window) {
                while (packets_received < packets_in_window) {
                    struct udp_packet pkt;
                    struct sockaddr_storage udp_cli_addr;
                    socklen_t addr_len = sizeof udp_cli_addr;

                    // Receive datagram
                    ssize_t n = recvfrom(udp_sockfd, &pkt, sizeof pkt, 0,
                                         (struct sockaddr *)&udp_cli_addr, &addr_len);
                    if (n == -1) {
                        if (errno == EINTR) continue;
                        break; // SO_RCVTIMEO expired :(
                    }

                    if ((size_t)n < offsetof(struct udp_packet, data)) continue;

                    // convert header fields from Network Byte Order
                    int32_t seq = (int32_t)ntohl((uint32_t)pkt.seq);
                    int32_t data_size = (int32_t)ntohl((uint32_t)pkt.data_size);

                    int idx = seq - current_window_start;
                    if (idx >= 0 && idx < packets_in_window && !received[idx]) {
                        int offset = seq * PAYLOAD_SIZE;
                        if (data_size > 0 && data_size <= PAYLOAD_SIZE &&
                            offset + data_size <= file_size) {
                            received[idx] = 1;
                            packets_received++;
                            memcpy(buffer + offset, pkt.data, (size_t)data_size);
                        }
                    }
                }

                // make ACK/NACK report and send it to client
                struct ack_packet ack_report;
                memset(&ack_report, 0, sizeof ack_report);
                int missing = 0;

                for (int i = 0; i < packets_in_window; i++) {
                    if (!received[i]) {
                        ack_report.missing_seqs[missing++] =
                            (int32_t)htonl((uint32_t)(current_window_start + i));
                    }
                }
                ack_report.missing_count = (int32_t)htonl((uint32_t)missing);

                if (sendall(new_fd, &ack_report, sizeof ack_report) == -1) {
                    perror("sendall ack_report");
                    transfer_ok = 0;
                    break;
                }
            }

            free(received);
            current_window_start += packets_in_window;
        }

        // verify integrity
        if (transfer_ok) {
            unsigned char calculated_hash[HASH_SIZE];
            printf("Archivo recibido. Verificando integridad...\n");
            calculate_sha256((unsigned char *)buffer, (size_t)file_size, calculated_hash);
            printHex(calculated_hash);
            compareHash(file_info.sha256_hash, calculated_hash);

            if (sendall(new_fd, "Transmision Finalizada", 22) == -1) {
                perror("sendall final response");
            }
        }

        close(new_fd);
    }

    free(buffer);
    close(sockfd);
    close(udp_sockfd);
    return 0;
}
