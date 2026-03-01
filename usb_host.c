#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/input.h>
#include <getopt.h>
#include <pthread.h>

#include "window_monitor.h"

void print_usage(const char *program_name) {
  printf("Usage: %s [OPTIONS]\n", program_name);
  printf("Options:\n");
  printf("  -d, --device <path>     HID device path (default: auto-detect all mice)\n");
  printf("  -p, --port <port>       UDP port (default: 5555)\n");
  printf("  -i, --ip <address>      Destination IP (default: auto-discover on LAN)\n");
  printf("  -w, --window <name>     Target window name (optional)\n");
  printf("  -s, --scale <float>     Sensitivity scale (default: 1.0)\n");
  printf("  -h, --help              Show this help message\n");
}

#define DISCOVERY_PORT 5556
static const char *DISCOVER_MSG = "USBHID_DISCOVER";
static const char *DISCOVER_REPLY = "USBHID_HERE";

static inline int clamp_int(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

#ifndef BITS_PER_LONG
#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#endif
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define TEST_BIT(bit, array) ((array[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1)

static int is_mouse_device(int fd) {
  unsigned long evbit[NLONGS(EV_MAX)] = {0};
  if (ioctl(fd, EVIOCGBIT(0, EV_MAX), evbit) < 0) return 0;
  if (!TEST_BIT(EV_REL, evbit) && !TEST_BIT(EV_KEY, evbit)) return 0;

  int rel_ok = 0;
  if (TEST_BIT(EV_REL, evbit)) {
    unsigned long relbit[NLONGS(REL_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_REL, REL_MAX), relbit) >= 0) {
      if (TEST_BIT(REL_X, relbit) && TEST_BIT(REL_Y, relbit)) rel_ok = 1;
    }
  }

  int btn_ok = 0;
  if (TEST_BIT(EV_KEY, evbit)) {
    unsigned long keybit[NLONGS(KEY_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, KEY_MAX), keybit) >= 0) {
      if (TEST_BIT(BTN_LEFT, keybit) || TEST_BIT(BTN_MOUSE, keybit)) btn_ok = 1;
    }
  }

  return rel_ok || btn_ok;
}

static int discover_peer_ip(char out_ip[INET_ADDRSTRLEN]) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) { perror("socket"); return -1; }

  int yes = 1;
  setsockopt(s, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));

  struct sockaddr_in bind_addr = {0};
  bind_addr.sin_family = AF_INET;
  bind_addr.sin_addr.s_addr = INADDR_ANY;
  bind_addr.sin_port = 0; // ephemeral
  if (bind(s, (struct sockaddr*)&bind_addr, sizeof(bind_addr)) < 0) {
    perror("bind"); close(s); return -1;
  }

  struct sockaddr_in baddr = {0};
  baddr.sin_family = AF_INET;
  baddr.sin_port = htons(DISCOVERY_PORT);
  baddr.sin_addr.s_addr = INADDR_BROADCAST;

  struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
  setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  for (int attempt = 0; attempt < 3; ++attempt) {
    ssize_t sn = sendto(s, DISCOVER_MSG, strlen(DISCOVER_MSG), 0, (struct sockaddr*)&baddr, sizeof(baddr));
    if (sn < 0) perror("sendto (discover)");

    char buf[128];
    struct sockaddr_in src; socklen_t sl = sizeof(src);
    ssize_t rn = recvfrom(s, buf, sizeof(buf)-1, 0, (struct sockaddr*)&src, &sl);
    if (rn > 0) {
      buf[rn] = '\0';
      if (strncmp(buf, DISCOVER_REPLY, strlen(DISCOVER_REPLY)) == 0) {
        inet_ntop(AF_INET, &src.sin_addr, out_ip, INET_ADDRSTRLEN);
        printf("Auto-discovery: found peer at %s (attempt %d)\n", out_ip, attempt + 1);
        close(s);
        return 0;
      }
    }
  }

  close(s);
  return -1;
}

int main(int argc, char *argv[]) {

  char *device = NULL; // Auto-detect by default
  int UDP_PORT = 5555;
  char *PI_ZERO_IP = NULL; // Auto-discover by default
  char *target_window = NULL;
  double scale = 1.0;

  static struct option long_options[] = {
    {"device", required_argument, 0, 'd'},
    {"port",   required_argument, 0, 'p'},
    {"ip",     required_argument, 0, 'i'},
    {"window", required_argument, 0, 'w'},
    {"scale",  required_argument, 0, 's'},
    {"help",   no_argument,       0, 'h'},
    {0, 0, 0, 0}
  };

  int opt;
  int option_index = 0;

  while ((opt = getopt_long(argc, argv, "d:p:i:w:s:h", long_options, &option_index)) != -1) {
    switch (opt) {
      case 'd':
        device = optarg;
        break;
      case 'p':
        UDP_PORT = atoi(optarg);
        break;
      case 'i':
        PI_ZERO_IP = optarg;
        break;
      case 'w':
        target_window = optarg;
        break;
      case 's':
        scale = atof(optarg);
        if (scale <= 0.01) scale = 0.01;
        if (scale > 32.0) scale = 32.0;
        break;
      case 'h':
        print_usage(argv[0]);
        return 0;
      default:
        print_usage(argv[0]);
        return 1;
    }
  }

  struct sockaddr_in pi_addr;
  struct input_event ev;
  unsigned char buttons = 0;
  int accum_dx = 0;
  int accum_dy = 0;
  char report[3] = {0, 0, 0};

  // Create UDP socket
  int sock_fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock_fd < 0) {
    perror("Failed to get socket");
    return 1;
  }
  printf("Opened socket: %d\n", sock_fd);

  // Resolve destination IP: given or auto-discover
  char discovered_ip[INET_ADDRSTRLEN] = {0};
  if (!PI_ZERO_IP) {
    if (discover_peer_ip(discovered_ip) == 0) {
      PI_ZERO_IP = discovered_ip;
    } else {
      fprintf(stderr, "Auto-discovery failed. You can specify IP with -i.\n");
      close(sock_fd);
      return 1;
    }
  }

  // Setup destination address
  memset(&pi_addr, 0, sizeof(pi_addr));
  pi_addr.sin_family = AF_INET;
  pi_addr.sin_port = htons(UDP_PORT);
  if (inet_pton(AF_INET, PI_ZERO_IP, &pi_addr.sin_addr) <= 0) {
    perror("Invalid IP address");
    close(sock_fd);
    return 1;
  }

  printf("Forwarding to %s:%d\n", PI_ZERO_IP, UDP_PORT);

  // Start window monitoring thread
  if (target_window) {
    if (start_window_monitor(target_window) != 0) {
      close(sock_fd);
      return 1;
    }
  }

  // Open mouse devices: either specific device or auto-detect all mice under /dev/input
  int fds[64];
  char paths[64][PATH_MAX];
  int nfds = 0;

  if (device) {
    int fd = open(device, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
      perror("Failed to open specified device");
      close(sock_fd);
      return 1;
    }
    fds[nfds] = fd;
    snprintf(paths[nfds], sizeof(paths[nfds]), "%s", device);
    nfds++;
  } else {
    DIR *dir = opendir("/dev/input");
    if (!dir) {
      perror("opendir /dev/input");
      close(sock_fd);
      return 1;
    }
    struct dirent *de;
    while ((de = readdir(dir)) != NULL && nfds < 64) {
      if (strncmp(de->d_name, "event", 5) != 0) continue;
      char full[PATH_MAX];
      snprintf(full, sizeof(full), "/dev/input/%s", de->d_name);
      int fd = open(full, O_RDONLY | O_NONBLOCK);
      if (fd < 0) continue;
      if (is_mouse_device(fd)) {
        fds[nfds] = fd;
        snprintf(paths[nfds], sizeof(paths[nfds]), "%s", full);
        nfds++;
      } else {
        close(fd);
      }
    }
    closedir(dir);
    if (nfds == 0) {
      fprintf(stderr, "No mouse devices found.\n");
      close(sock_fd);
      return 1;
    }
  }

  printf("Capturing from %d mouse device(s):\n", nfds);
  for (int i = 0; i < nfds; ++i) {
    printf("  %s (fd=%d)\n", paths[i], fds[i]);
  }

  // Prepare poll descriptors
  struct pollfd pfds[64];
  for (int i = 0; i < nfds; ++i) {
    pfds[i].fd = fds[i];
    pfds[i].events = POLLIN;
    pfds[i].revents = 0;
  }

  // Event loop: read from any device
  while (1) {
    int pr = poll(pfds, nfds, -1);
    if (pr < 0) {
      if (errno == EINTR) continue;
      perror("poll");
      break;
    }
    for (int i = 0; i < nfds; ++i) {
      if (!(pfds[i].revents & POLLIN)) continue;
      while (1) {
        ssize_t r = read(pfds[i].fd, &ev, sizeof(ev));
        if (r < 0) {
          if (errno == EAGAIN || errno == EWOULDBLOCK) break;
          perror("read");
          break;
        }
        if (r != sizeof(ev)) break;

        if (target_window && !should_forward_events()) {
          continue;
        }

        if (ev.type == EV_KEY) {
          if (ev.code == BTN_LEFT) {
            buttons = ev.value ? (buttons | 1) : (buttons & ~1);
          } else if (ev.code == BTN_RIGHT) {
            buttons = ev.value ? (buttons | 2) : (buttons & ~2);
          } else if (ev.code == BTN_MIDDLE) {
            buttons = ev.value ? (buttons | 4) : (buttons & ~4);
          } else if (ev.code == BTN_SIDE || ev.code == BTN_BACK) {
            buttons = ev.value ? (buttons | 8) : (buttons & ~8);
          } else if (ev.code == BTN_EXTRA || ev.code == BTN_FORWARD) {
            buttons = ev.value ? (buttons | 16) : (buttons & ~16);
          }
          // Immediate button state change for responsiveness
          report[0] = (char)buttons;
          report[1] = 0;
          report[2] = 0;
          sendto(sock_fd, report, 3, 0, (struct sockaddr*)&pi_addr, sizeof(pi_addr));
        }
        else if (ev.type == EV_REL) {
          if (ev.code == REL_X) {
            accum_dx += ev.value;
          } else if (ev.code == REL_Y) {
            accum_dy += ev.value;
          }
        }
        else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
          double vx = accum_dx * scale;
          double vy = accum_dy * scale;
          int total_x = (int)(vx >= 0 ? vx + 0.5 : vx - 0.5);
          int total_y = (int)(vy >= 0 ? vy + 0.5 : vy - 0.5);
          while (total_x != 0 || total_y != 0) {
            int chunk_x = clamp_int(total_x, -127, 127);
            int chunk_y = clamp_int(total_y, -127, 127);
            report[0] = (char)buttons;
            report[1] = (char)chunk_x;
            report[2] = (char)chunk_y;
            sendto(sock_fd, report, 3, 0, (struct sockaddr*)&pi_addr, sizeof(pi_addr));
            total_x -= chunk_x;
            total_y -= chunk_y;
          }
          accum_dx = 0;
          accum_dy = 0;
        }
      }
    }
  }

  // Cleanup
  for (int i = 0; i < nfds; ++i) close(fds[i]);
  close(sock_fd);
  return 0;
}