/* Declarations that let the POSIX half of bfradiod.c be TYPE-CHECKED on a
 * Windows development machine. Never linked, never shipped, never included by
 * anything that runs.
 *
 * Why this exists:
 *
 * The relay builds on Windows for the test suite and on Linux for real, and the
 * two halves are chosen with #ifdef _WIN32. That means the POSIX half -- the
 * fork/pipe/execlp webhook path -- is invisible to the only compiler on the dev
 * box. Twice in a row that shipped a compile error to a server: once a freopen
 * whose result glibc insists you use, and once a pair of bare `return;`
 * statements left behind when the function changed to return int. Both were
 * caught by gcc on the target machine, in the middle of somebody's deployment,
 * which is the worst possible place to find out.
 *
 * So build.bat now runs cl /Zs (syntax check, no code generation) over
 * bfradiod.c with BFR_FORCE_POSIX defined, and this header stands in for the
 * system headers that branch includes. It cannot catch everything a real Linux
 * build would -- it knows nothing of glibc's warn_unused_result attributes or
 * of feature-test macros -- but it catches the whole class of errors that comes
 * from editing code you cannot compile: wrong return types, wrong argument
 * counts, misspelled identifiers, unbalanced braces.
 *
 * If the real POSIX block in bfradiod.c gains an include or a typedef, add it
 * here too, or the gate quietly stops covering it.
 */

#ifndef BFR_POSIX_SHIM_H
#define BFR_POSIX_SHIM_H

/* --- types the POSIX branch of bfradiod.c defines for itself ------------- */
typedef int socklen_t;
typedef int pid_t;
typedef unsigned short sa_family_t;
typedef unsigned int   in_addr_t;
typedef unsigned short in_port_t;

/* --- sockets: enough shape for the relay's use of them ------------------- */
#define AF_INET      2
#define SOCK_DGRAM   2
#define INADDR_ANY        ((in_addr_t)0x00000000)
#define INADDR_BROADCAST  ((in_addr_t)0xffffffff)

struct in_addr { in_addr_t s_addr; };
struct sockaddr { sa_family_t sa_family; char sa_data[14]; };
struct sockaddr_in {
    sa_family_t    sin_family;
    in_port_t      sin_port;
    struct in_addr sin_addr;
    char           sin_zero[8];
};

int    socket(int, int, int);
int    bind(int, const struct sockaddr*, socklen_t);
long   recvfrom(int, void*, unsigned long, int, struct sockaddr*, socklen_t*);
long   sendto(int, const void*, unsigned long, int, const struct sockaddr*, socklen_t);
unsigned short htons(unsigned short);
unsigned short ntohs(unsigned short);
char*  inet_ntoa(struct in_addr);

/* --- select ------------------------------------------------------------- */
#define FD_SETSIZE 1024
typedef struct { unsigned long fds_bits[FD_SETSIZE / 32]; } fd_set;
void FD_ZERO(fd_set*);
void FD_SET(int, fd_set*);
struct timeval_shim { long tv_sec; long tv_usec; };
#define timeval timeval_shim
int select(int, fd_set*, fd_set*, fd_set*, struct timeval*);

/* --- process and descriptor plumbing, which is the point of all this ----- */
#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define O_WRONLY      1
#define F_SETFD       2
#define FD_CLOEXEC    1

int   pipe(int[2]);
pid_t fork(void);
int   dup2(int, int);
int   close(int);
int   open(const char*, int, ...);
long  write(int, const void*, unsigned long);
int   execlp(const char*, const char*, ...);
void  _exit(int);
int   fcntl(int, int, ...);

/* --- signals ------------------------------------------------------------ */
#define SIGCHLD 17
#define SIGPIPE 13
#define SIG_IGN ((void (*)(int))1)
void (*signal(int, void (*)(int)))(int);

/* --- what the POSIX branch of bfradiod.c would have defined ------------- */
typedef int SOCKTYPE;
#define CLOSESOCK close
#define BADSOCK   (-1)
#define BFR_HAVE_WEBHOOK 1

#endif /* BFR_POSIX_SHIM_H */
