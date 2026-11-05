/*
 * Verify that isatty accepts /dev/tty and rejects /dev/null both after
 * open and when a child inherits them as stderr and stdin, respectively.
 * Report the original terminal status of stdin, stdout, and stderr.
 */

#include <fcntl.h>
#include <process.h>
#include <stdio.h>
#include <unistd.h>

static int check_isatty(int fd, int expected, const char *description)
{
    int result = isatty(fd);

    printf("%s: %s, isatty returned %d\n",
           result == expected ? "PASSED" : "FAILED", description, result);
    return result != expected;
}

int main(int argc, char **argv)
{
    char *child_args[] = { argv[0], "child", NULL };
    int fd, failed, status;

    if (argc == 2)
    {
        failed = check_isatty(STDIN_FILENO, 0, "inherited /dev/null on stdin");
        failed |= check_isatty(STDERR_FILENO, 1, "inherited /dev/tty on stderr");
        return failed;
    }

    printf("Original streams: isatty(stdin)=%d, isatty(stdout)=%d, isatty(stderr)=%d\n",
           isatty(STDIN_FILENO), isatty(STDOUT_FILENO), isatty(STDERR_FILENO));

    fd = open("/dev/null", O_RDONLY);
    if (fd < 0)
    {
        perror("open /dev/null");
        return 1;
    }
    failed = check_isatty(fd, 0, "directly opened /dev/null");

    if (dup2(fd, STDIN_FILENO) < 0)
    {
        perror("dup2 /dev/null onto stdin");
        close(fd);
        return 1;
    }
    if (fd != STDIN_FILENO)
        close(fd);

    fd = open("/dev/tty", O_WRONLY);
    if (fd < 0)
    {
        perror("open /dev/tty");
        return 1;
    }
    failed |= check_isatty(fd, 1, "directly opened /dev/tty");
    if (dup2(fd, STDERR_FILENO) < 0)
    {
        perror("dup2 /dev/tty onto stderr");
        close(fd);
        return 1;
    }
    if (fd != STDERR_FILENO)
        close(fd);

    fflush(stdout);
    status = spawnvp(P_WAIT, argv[0], child_args);
    if (status < 0)
        perror("spawn child");
    else if (status != 0)
        fprintf(stderr, "child exited with status %d\n", status);

    return failed || status != 0;
}
