/* Gate G1: the smallest resource manager. Reading /dev/hl_hello returns
 * one line. With -s it attaches through secpol_resmgr_attach(), so the
 * same binary shows the security-policy path works.
 * Gate G3 kills and restarts this process under QPLMS. */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/resmgr.h>
#include <secpol/secpol.h>

/* Not const: SETIOV() takes a void * (QNX 8.0 unistd.h). Never written. */
static char k_text[] = "hello from holdline\n";
#define TEXT_LEN (sizeof k_text - 1)

static resmgr_connect_funcs_t g_connect;
static resmgr_io_funcs_t g_io;
static iofunc_attr_t g_attr;

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) {
        return status;
    }
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) {
        return ENOSYS;
    }
    size_t n = 0;
    if (ocb->offset >= 0 && (size_t)ocb->offset < TEXT_LEN) {
        n = TEXT_LEN - (size_t)ocb->offset;
        if (n > msg->i.nbytes) {
            n = msg->i.nbytes;
        }
    }
    _IO_SET_READ_NBYTES(ctp, (long)n);
    if (n == 0) {
        return _RESMGR_NPARTS(0);
    }
    SETIOV(ctp->iov, k_text + ocb->offset, n);
    ocb->offset += (off_t)n;
    return _RESMGR_NPARTS(1);
}

int main(int argc, char **argv)
{
    const char *path = "/dev/hl_hello";
    bool use_secpol = false;
    int opt;
    while ((opt = getopt(argc, argv, "sp:")) != -1) {
        switch (opt) {
        case 's': use_secpol = true; break;
        case 'p': path = optarg; break;
        default:
            fprintf(stderr, "usage: %s [-s] [-p path]\n", argv[0]);
            return 2;
        }
    }

    (void)pthread_setname_np(pthread_self(), "hello_rm");

    dispatch_t *dpp = dispatch_create();
    if (dpp == NULL) {
        perror("dispatch_create");
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &g_connect, _RESMGR_IO_NFUNCS, &g_io);
    g_io.read = io_read;
    iofunc_attr_init(&g_attr, S_IFNAM | 0444, NULL, NULL);
    g_attr.nbytes = (off_t)TEXT_LEN;

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;

    int id;
    if (use_secpol) {
        id = secpol_resmgr_attach(NULL, dpp, &rattr, path, _FTYPE_ANY, 0,
                                  &g_connect, &g_io, &g_attr, NULL);
    } else {
        id = resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &g_connect, &g_io, &g_attr);
    }
    if (id == -1) {
        fprintf(stderr, "attach %s failed: %s\n", path, strerror(errno));
        return 1;
    }
    printf("hello_rm: %s attached (%s), pid %d\n", path,
           use_secpol ? "secpol_resmgr_attach" : "resmgr_attach", (int)getpid());
    fflush(stdout);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (ctp == NULL) {
        perror("dispatch_context_alloc");
        return 1;
    }
    for (;;) {
        ctp = dispatch_block(ctp);
        if (ctp == NULL) {
            perror("dispatch_block");
            return 1;
        }
        (void)dispatch_handler(ctp);
    }
}
