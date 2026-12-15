// Minimal PID 1 for the T1 (multi-node, emulated) guest: mount proc/sys, print the guest's
// NUMA view, run every program listed in /tests/run.list, then power off.
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void cat(const char* path) {
  FILE* f = fopen(path, "r");
  if (!f) { printf("(cannot read %s)\n", path); return; }
  char b[512];
  while (fgets(b, sizeof b, f)) fputs(b, stdout);
  fclose(f);
}

int main(void) {
  mount("proc", "/proc", "proc", 0, NULL);
  mount("sysfs", "/sys", "sysfs", 0, NULL);
  mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
  setvbuf(stdout, NULL, _IONBF, 0);
  puts("=== T1 GUEST BEGIN ===");
  cat("/proc/version");
  puts("--- nodes:"); 
  for (int n = 0; n < 16; n++) {
    char p[96];
    snprintf(p, sizeof p, "/sys/devices/system/node/node%d/cpulist", n);
    if (access(p, R_OK) != 0) continue;
    printf("node%d cpulist: ", n);
    cat(p);
    snprintf(p, sizeof p, "/sys/devices/system/node/node%d/meminfo", n);
    FILE* f = fopen(p, "r");
    char b[256];
    while (f && fgets(b, sizeof b, f)) if (strstr(b, "MemTotal")) fputs(b, stdout);
    if (f) fclose(f);
    snprintf(p, sizeof p, "/sys/devices/system/node/node%d/distance", n);
    printf("node%d distance: ", n);
    cat(p);
  }  puts("--- numa_balancing / thp:");
  cat("/proc/sys/kernel/numa_balancing");
  cat("/sys/kernel/mm/transparent_hugepage/enabled");
  int failed = 0;
  FILE* l = fopen("/tests/run.list", "r");
  char line[256];
  while (l && fgets(line, sizeof line, l)) {
    line[strcspn(line, "\n")] = 0;
    if (!*line) continue;
    if (strncmp(line, "cat ", 4) == 0) { printf("=== FILE %s\n", line + 4); cat(line + 4); continue; }
    printf("=== RUN %s\n", line);
    pid_t p = fork();
    if (p == 0) {
      char* argv[24] = {0};
      char* s = line;
      int n = 0;
      for (char* t = strtok(s, " "); t && n < 23; t = strtok(NULL, " ")) argv[n++] = t;
      setenv("NUMART_TEST_TIMEOUT", "1200", 1);
      execv(argv[0], argv);
      perror("execv");
      _exit(127);
    }
    int st = 0;
    waitpid(p, &st, 0);
    int rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    printf("=== EXIT %d %s\n", rc, line);
    if (rc) failed++;
  }
  printf("=== T1 GUEST END failed=%d ===\n", failed);
  sync();
  reboot(RB_POWER_OFF);
  return 0;
}
