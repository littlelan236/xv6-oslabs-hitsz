#include "kernel/types.h"
#include "kernel/stat.h"
#include "user/user.h"

// pingpong: two processes talking over two pipes.
//
//   parent --"ping"--> p2c --> child
//   child  --"pong"--> c2p --> parent
//
// A single pipe is unidirectional, so two pipes are needed for the
// two-way conversation.
int
main(int argc, char *argv[])
{
  int p2c[2];  // parent -> child
  int c2p[2];  // child  -> parent
  char buf[8];

  if (pipe(p2c) < 0 || pipe(c2p) < 0) {
    fprintf(2, "pingpong: pipe failed\n");
    exit(1);
  }

  // Remember the parent's pid before fork(): every process inherits this
  // value, so the child can report who its parent is.
  int ppid = getpid();
  int pid = fork();

  if (pid < 0) {
    fprintf(2, "pingpong: fork failed\n");
    exit(1);
  }

  if (pid == 0) {
    // In the child: close the ends we do not use.
    close(p2c[1]);  // child never writes to p2c
    close(c2p[0]);  // child never reads from c2p

    if (read(p2c[0], buf, 4) != 4) {
      fprintf(2, "pingpong: child read failed\n");
      exit(1);
    }
    close(p2c[0]);
    printf("%d: received ping from pid %d\n", getpid(), ppid);

    if (write(c2p[1], "pong", 4) != 4) {
      fprintf(2, "pingpong: child write failed\n");
      exit(1);
    }
    close(c2p[1]);
    exit(0);
  } else {
    // In the parent: close the ends we do not use.
    close(p2c[0]);  // parent never reads from p2c
    close(c2p[1]);  // parent never writes to c2p

    if (write(p2c[1], "ping", 4) != 4) {
      fprintf(2, "pingpong: parent write failed\n");
      exit(1);
    }
    // Closing the write end lets the child know the message is complete.
    close(p2c[1]);

    if (read(c2p[0], buf, 4) != 4) {
      fprintf(2, "pingpong: parent read failed\n");
      exit(1);
    }
    close(c2p[0]);
    printf("%d: received pong from pid %d\n", getpid(), pid);

    wait(0);
    exit(0);
  }
}
