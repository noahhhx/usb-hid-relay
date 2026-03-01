#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>

#define UDP_PORT 5555
#define DISCOVERY_PORT 5556
#define HID_DEVICE "/dev/hidg0"

static const char *DISCOVER_MSG = "USBHID_DISCOVER";
static const char *DISCOVER_REPLY = "USBHID_HERE";

int main() {
  int sock_fd, disc_fd, hid_fd;
  struct sockaddr_in server_addr, client_addr, disc_addr;
  socklen_t addr_len = sizeof(client_addr);
  unsigned char report[4];

  // Open HID device
  hid_fd = open(HID_DEVICE, O_WRONLY | O_NONBLOCK);
  if (hid_fd < 0) {
    perror("Failed to open HID device");
    return 1;
  }
  printf("Opened HID device: %s\n", HID_DEVICE);

  // Create UDP socket (data)
  sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock_fd < 0) {
    perror("Failed to create socket");
    close(hid_fd);
    return 1;
  }

  // Bind socket (data)
  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_addr.s_addr = INADDR_ANY;
  server_addr.sin_port = htons(UDP_PORT);

  if (bind(sock_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
    perror("Failed to bind socket");
    close(sock_fd);
    close(hid_fd);
    return 1;
  }

  // Create UDP socket (discovery)
  disc_fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (disc_fd < 0) {
    perror("Failed to create discovery socket");
    close(sock_fd);
    close(hid_fd);
    return 1;
  }

  memset(&disc_addr, 0, sizeof(disc_addr));
  disc_addr.sin_family = AF_INET;
  disc_addr.sin_addr.s_addr = INADDR_ANY;
  disc_addr.sin_port = htons(DISCOVERY_PORT);

  if (bind(disc_fd, (struct sockaddr*)&disc_addr, sizeof(disc_addr)) < 0) {
    perror("Failed to bind discovery socket");
    close(disc_fd);
    close(sock_fd);
    close(hid_fd);
    return 1;
  }

  printf("Listening on UDP port %d...\n", UDP_PORT);
  printf("Discovery responder on UDP port %d...\n", DISCOVERY_PORT);

  // Main loop
  while (1) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(sock_fd, &rfds);
    FD_SET(disc_fd, &rfds);
    int maxfd = sock_fd > disc_fd ? sock_fd : disc_fd;

    int rv = select(maxfd + 1, &rfds, NULL, NULL, NULL);
    if (rv < 0) {
      perror("select failed");
      break;
    }

    if (FD_ISSET(disc_fd, &rfds)) {
      char buf[128];
      struct sockaddr_in src;
      socklen_t slen = sizeof(src);
      ssize_t n = recvfrom(disc_fd, buf, sizeof(buf) - 1, 0, (struct sockaddr*)&src, &slen);
      if (n > 0) {
        buf[n] = '\0';
        if (strncmp(buf, DISCOVER_MSG, strlen(DISCOVER_MSG)) == 0) {
          // Reply to discovery with our presence
          sendto(disc_fd, DISCOVER_REPLY, strlen(DISCOVER_REPLY), 0, (struct sockaddr*)&src, slen);
          char ip[INET_ADDRSTRLEN];
          inet_ntop(AF_INET, &src.sin_addr, ip, sizeof(ip));
          printf("Discovery request from %s:%d → replied with '%s'\n", ip, ntohs(src.sin_port), DISCOVER_REPLY);
        }
      }
    }

    if (FD_ISSET(sock_fd, &rfds)) {
      ssize_t n = recvfrom(sock_fd, report, sizeof(report), 0,
                           (struct sockaddr*)&client_addr, &addr_len);

      if (n == 3) {
        // Pad to 4-byte HID report: [buttons, dx, dy, wheel=0]
        report[3] = 0;
        write(hid_fd, report, 4);
      } else if (n == 4) {
        write(hid_fd, report, 4);
      } else {
        // Ignore malformed packets
        continue;
      }
    }
  }

  close(disc_fd);
  close(sock_fd);
  close(hid_fd);
  return 0;
}