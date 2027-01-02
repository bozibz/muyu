/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119 */
/* macOS front end of the transport: the serial device /dev/cu.BLTH.
 *
 * macOS bluetoothd reaches an H4 controller through a BSD serial device (its "POSIX" transport: open, TIOCEXCL, tcgetattr,
 * cfmakeraw, tcsetattr, IOSSIOSPEED, then select + read on one thread and write on another). iPadOS uses the UART.SK kernel
 * control and a Skywalk pipe instead (qbt_transport.c). Both front ends implement qbt_transport.h over the same two byte FIFOs;
 * the UART, its speed and the controller's bring-up stay with the board's worker, so the line settings a client sets here are
 * recorded and answered, not applied. */
#include "qbt_transport.h"
#include "Sm8750BtTtyState.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <miscfs/devfs/devfs.h>
extern kern_return_t thread_terminate(thread_t);
#define BT_TTY_FIFO QBT_TTY_FIFO_BYTES
#define BT_TTY_NAME "cu.BLTH"
#define BT_LOG(fmt, ...) do { \
    if(qbt_bt_trace_enabled)printf(fmt " [uptime_ms=%llu]\n", ##__VA_ARGS__, qbt_bt_uptime_ms()); \
    else printf(fmt "\n", ##__VA_ARGS__); \
} while(0)
/* The ioctls of a 64-bit client (sys/ttycom.h, sys/filio.h, IOKit/serial/ioss.h). */
#define BT_TIOCGETA   0x40487413u
#define BT_TIOCSETA   0x80487414u
#define BT_TIOCSETAW  0x80487415u
#define BT_TIOCSETAF  0x80487416u
#define BT_TIOCEXCL   0x2000740du
#define BT_TIOCNXCL   0x2000740eu
#define BT_TIOCFLUSH  0x80047410u
#define BT_TIOCDRAIN  0x2000745eu
#define BT_TIOCOUTQ   0x40047473u
#define BT_TIOCMGET   0x4004746au
#define BT_TIOCMSET   0x8004746du
#define BT_TIOCMBIS   0x8004746cu
#define BT_TIOCMBIC   0x8004746bu
#define BT_TIOCSDTR   0x20007479u
#define BT_TIOCCDTR   0x20007478u
#define BT_FIONREAD   0x4004667fu
#define BT_FIONBIO    0x8004667eu
#define BT_FIOASYNC   0x8004667du
#define BT_IOSSIOSPEED 0x80085402u
struct bt_termios64 {
    uint64_t iflag,oflag,cflag,lflag;
    uint8_t cc[20];
    uint32_t pad;
    uint64_t ispeed,ospeed;
};
_Static_assert(sizeof(struct bt_termios64) == 72, "27.3 termios64 ABI");
static struct qbt_transport_ops bt_ops;
/* Kernel STARTUP records are not run for this kext. Initialize before any
 * sysctl or cdev can expose the transport, and retain the lock while its
 * worker and device callbacks exist. */
static lck_grp_t *bt_tty_grp;
static lck_mtx_t bt_tty_lock;
static unsigned bt_tty_init_claimed;
static unsigned bt_stopping, bt_callbacks;

/* The admission gate lives longer than the mutex. Late cdev calls cannot
 * enter after shutdown, even from an already-open descriptor. */
static void bt_callback_leave(unsigned *active)
{
    if (*active) __atomic_sub_fetch(&bt_callbacks,1u,__ATOMIC_SEQ_CST);
}
static bool bt_callback_enter(void)
{
    __atomic_add_fetch(&bt_callbacks,1u,__ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&bt_stopping,__ATOMIC_SEQ_CST)) return true;
    __atomic_sub_fetch(&bt_callbacks,1u,__ATOMIC_SEQ_CST);
    return false;
}
static struct {
    int major;
    void *node;
    bool open,closing,node_thread;
    bool rsel_used,wsel_used;
    struct selinfo rsel,wsel;
    struct bt_termios64 termios;
    uint32_t speed;
    bool tx_dirty;
    uint64_t tx_session;
    uint32_t rx_head,rx_len,tx_head,tx_len;
    uint8_t rx[BT_TTY_FIFO],tx[BT_TTY_FIFO];
    int boot;           /* -1 pending, 0 ready, else errno */
    bool power_pending;
    int power_result;
    char firmware[64];
    uint64_t rx_dropped;
} bt_tty={.major=-1,.boot=-1,.speed=115200};

/* Native stack activity: power requests, boot-state reads, opens, speed requests. */
volatile uint32_t qbt_transport_activity[4];
volatile uint32_t qbt_transport_drain_waiters;
static inline void bt_tty_count(unsigned index)
{
    (void)__atomic_add_fetch(&qbt_transport_activity[index],1u,__ATOMIC_RELAXED);
}
static void bt_kick(void)
{
    if(bt_ops.wake)bt_ops.wake(bt_ops.context);
}
static void bt_tty_cancel_drain(void)
{
    ++bt_tty.tx_session;
    bt_tty.tx_dirty=false;
    wakeup(&bt_tty.tx_dirty);
}
bool qbt_transport_wire_idle(void)
{
    lck_mtx_lock(&bt_tty_lock);
    bool empty=bt_tty.tx_len==0;
    if(empty && bt_tty.tx_dirty) {
        bt_tty.tx_dirty=false;
        wakeup(&bt_tty.tx_dirty);
    }
    lck_mtx_unlock(&bt_tty_lock);
    return empty;
}
void qbt_transport_finish_close(void)
{
    lck_mtx_lock(&bt_tty_lock);
    if(bt_tty.closing) {
        bt_tty.closing=false;
        wakeup(&bt_tty.closing);
    }
    lck_mtx_unlock(&bt_tty_lock);
}
void qbt_transport_boot_pending(void)
{
    lck_mtx_lock(&bt_tty_lock);
    bt_tty.boot=-1;
    lck_mtx_unlock(&bt_tty_lock);
}
static void bt_tty_termios_default(void)
{
    memset(&bt_tty.termios,0,sizeof(bt_tty.termios));
    /* The hardware line: 8N1, CREAD, RTS/CTS. */
    bt_tty.termios.cflag=0x300|0x800|0x8000|0x10000|0x20000;
    bt_tty.termios.ispeed=bt_tty.termios.ospeed=bt_tty.speed;
}
static void bt_tty_fifo_put(uint8_t *fifo,uint32_t head,uint32_t *len,const uint8_t *data,uint32_t n)
{
    uint32_t at=(head+*len)%BT_TTY_FIFO,first=MIN(n,BT_TTY_FIFO-at);
    memcpy(fifo+at,data,first);memcpy(fifo,data+first,n-first);
    *len+=n;
}
static void bt_tty_fifo_get(const uint8_t *fifo,uint32_t *head,uint32_t *len,uint8_t *data,uint32_t n)
{
    uint32_t first=MIN(n,BT_TTY_FIFO-*head);
    memcpy(data,fifo+*head,first);memcpy(data+first,fifo,n-first);
    *head=(*head+n)%BT_TTY_FIFO;*len-=n;
}
/* Called with the lock held: readers, then select and kqueue. */
static void bt_tty_wake_readers(void)
{
    wakeup(&bt_tty.rx_len);
    if(bt_tty.rsel_used){bt_tty.rsel_used=false;selwakeup(&bt_tty.rsel);}
}
static void bt_tty_wake_writers(void)
{
    wakeup(&bt_tty.tx_len);
    if(bt_tty.wsel_used){bt_tty.wsel_used=false;selwakeup(&bt_tty.wsel);}
}

/* UART owner side. receive returns the bytes taken: all of them while nobody has the device open (discarded), else what
 * fits in the FIFO; the owner keeps the rest and offers it again. */
uint32_t qbt_transport_receive(const uint8_t *data,uint32_t n)
{
    if(!n) return 0;
    lck_mtx_lock(&bt_tty_lock);
    if(!bt_tty.open || bt_tty.closing || bt_tty.boot) {
        bt_tty.rx_dropped+=n;lck_mtx_unlock(&bt_tty_lock);return n;
    }
    if(n>BT_TTY_FIFO-bt_tty.rx_len) n=BT_TTY_FIFO-bt_tty.rx_len;
    if(n) {
        bt_tty_fifo_put(bt_tty.rx,bt_tty.rx_head,&bt_tty.rx_len,data,n);
        bt_tty_wake_readers();
    }
    lck_mtx_unlock(&bt_tty_lock);
    return n;
}
uint32_t qbt_transport_tx_pending(void)
{
    lck_mtx_lock(&bt_tty_lock);
    uint32_t n=bt_tty.tx_len;
    lck_mtx_unlock(&bt_tty_lock);
    return n;
}
uint32_t qbt_transport_tx_take(uint8_t *data,uint32_t max)
{
    lck_mtx_lock(&bt_tty_lock);
    uint32_t n=bt_tty.tx_len<max?bt_tty.tx_len:max;
    bt_tty_fifo_get(bt_tty.tx,&bt_tty.tx_head,&bt_tty.tx_len,data,n);
    if(n) bt_tty_wake_writers();
    lck_mtx_unlock(&bt_tty_lock);
    return n;
}
uint32_t qbt_transport_tx_take_sco(uint8_t *data,uint32_t max,bool *prefix)
{
    *prefix=false;
    lck_mtx_lock(&bt_tty_lock);
    uint32_t n=0;
    if(bt_tty.open && !bt_tty.closing && !bt_tty.boot)
        n=sm8750_bt_tty_sco_bytes(bt_tty.tx,BT_TTY_FIFO,bt_tty.tx_head,bt_tty.tx_len,max,prefix);
    if(n) {
        bt_tty_fifo_get(bt_tty.tx,&bt_tty.tx_head,&bt_tty.tx_len,data,n);
        bt_tty_wake_writers();
    }
    lck_mtx_unlock(&bt_tty_lock);
    return n;
}
bool qbt_transport_active(void)
{
    lck_mtx_lock(&bt_tty_lock);
    bool active=bt_tty.open && !bt_tty.closing && !bt_tty.boot;
    lck_mtx_unlock(&bt_tty_lock);return active;
}

/* Asks the worker to start the controller and waits for its result (the worker keeps a running controller as it is).
 * Called without the lock; returns 0 or an errno. */
static int bt_tty_power_on(void)
{
    int error=0,result;
    struct timespec timeout={30,0};
    lck_mtx_lock(&bt_tty_lock);
    /* Wait for any in-flight bring-up (30 s bound as btopen/btboot) before starting power_pending. */
    while(bt_tty.boot<0 && !error)error=msleep(&bt_tty.boot,&bt_tty_lock,PZERO|PCATCH,"btopen",&timeout);
    if(error || __atomic_load_n(&bt_stopping,__ATOMIC_ACQUIRE) || bt_tty.power_pending || !bt_ops.power){lck_mtx_unlock(&bt_tty_lock);return error?error:EBUSY;}
    bt_tty.power_pending=true;bt_tty.power_result=EINPROGRESS;
    lck_mtx_unlock(&bt_tty_lock);
    error=bt_ops.power(bt_ops.context,true);
    lck_mtx_lock(&bt_tty_lock);
    if(error){
        bt_tty.power_pending=false;bt_tty.power_result=error;
    }else if(!bt_tty.power_pending && bt_tty.boot<0){
        /* If an earlier H4 TX failure raced before transportPower took fLock and queued a fresh bring-up, wait for it. */
        bt_tty.power_pending=true;bt_tty.power_result=EINPROGRESS;
    }
    while(bt_tty.power_pending && !error)error=msleep(&bt_tty.power_pending,&bt_tty_lock,PZERO|PCATCH,"btpower",&timeout);
    if(error && bt_tty.power_pending)bt_tty.power_pending=false;
    result=bt_tty.power_result;lck_mtx_unlock(&bt_tty_lock);
    return error?error:result;
}

/* The serial device. One client at a time, as the daemon asks with TIOCEXCL. */
static int bt_tty_open(dev_t dev __unused,int flags __unused,int devtype __unused,struct proc *p)
{
    unsigned active __attribute__((cleanup(bt_callback_leave)))=bt_callback_enter();
    if(!active)return ENXIO;
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] open begin pid=%d",proc_pid(p));
    lck_mtx_lock(&bt_tty_lock);
    /* Wait up to the same 30 s bring-up bound as btopen/btboot while the worker drains a closing client (qbt_tty.patch 53670d214535). */
    struct timespec handoff={30,0};
    while(bt_tty.closing && !__atomic_load_n(&bt_stopping,__ATOMIC_ACQUIRE)) {
        int werr=msleep(&bt_tty.closing,&bt_tty_lock,PZERO|PCATCH,"bthandoff",&handoff);
        if(werr) {
            lck_mtx_unlock(&bt_tty_lock);
            return werr==EWOULDBLOCK?EBUSY:werr;
        }
    }
    if(bt_tty.open || __atomic_load_n(&bt_stopping,__ATOMIC_ACQUIRE)){
        lck_mtx_unlock(&bt_tty_lock);
        if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] open end error=%d",EBUSY);
        return EBUSY;
    }
    bt_tty.open=true;
    bt_tty.tx_dirty=false;
    bt_tty.rx_head=bt_tty.rx_len=bt_tty.tx_head=bt_tty.tx_len=0;
    bt_tty_termios_default();
    int boot=bt_tty.boot;
    /* The worker's first bring-up may still be running: wait for its result before deciding. */
    struct timespec timeout={30,0};
    int error=0;
    while(bt_tty.boot<0 && !error)error=msleep(&bt_tty.boot,&bt_tty_lock,PZERO|PCATCH,"btopen",&timeout);
    boot=bt_tty.boot;
    lck_mtx_unlock(&bt_tty_lock);
    bt_tty_count(2);
    /* A client on a stopped controller restarts it. */
    if(!error && boot>0)error=bt_tty_power_on();
    BT_LOG("[bluetooth tty] open pid=%d boot=%d error=%d",proc_pid(p),boot,error);
    if(error) {
        lck_mtx_lock(&bt_tty_lock);bt_tty.open=false;lck_mtx_unlock(&bt_tty_lock);
        if(error==EWOULDBLOCK)error=EIO;
    }
    else bt_kick();
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] open end error=%d",error);
    return error;
}
static int bt_tty_close(dev_t dev __unused,int flags __unused,int devtype __unused,struct proc *p __unused)
{
    unsigned active __attribute__((cleanup(bt_callback_leave)))=bt_callback_enter();
    if(!active)return ENXIO;
    lck_mtx_lock(&bt_tty_lock);
    bt_tty.closing=(bt_tty.boot==0);
    bt_tty.open=false;
    bt_tty_cancel_drain();
    bt_tty_wake_readers();bt_tty_wake_writers();
    BT_LOG("[bluetooth tty] close rx_dropped=%llu",bt_tty.rx_dropped);
    bt_tty.rx_head=bt_tty.rx_len=bt_tty.tx_head=bt_tty.tx_len=0;
    lck_mtx_unlock(&bt_tty_lock);
    bt_kick();
    return 0;
}
/* Called with the lock held. 0 while I/O may go on, EAGAIN while the controller starts. */
static int bt_tty_io_status(void)
{
    return sm8750_bt_tty_io_status(bt_tty.open,bt_tty.closing,bt_tty.boot);
}
static int bt_tty_read(dev_t dev __unused,struct uio *uio,int ioflag)
{
    unsigned active __attribute__((cleanup(bt_callback_leave)))=bt_callback_enter();
    if(!active)return ENXIO;
    uint8_t chunk[512];
    int error=0;
    lck_mtx_lock(&bt_tty_lock);
    while(sm8750_bt_tty_read_step(bt_tty.open,bt_tty.closing,bt_tty.boot,(ioflag&IO_NDELAY)!=0,bt_tty.rx_len,&error)==SM8750_BT_TTY_BLOCK) {
        error=msleep(&bt_tty.rx_len,&bt_tty_lock,PZERO|PCATCH,"btread",NULL);
        if(error) break;
    }
    if(error){lck_mtx_unlock(&bt_tty_lock);return error;}
    bool taken=false;
    while(bt_tty.rx_len && uio_resid(uio)>0) {
        uint32_t n=(uint32_t)MIN((user_ssize_t)MIN(bt_tty.rx_len,sizeof(chunk)),uio_resid(uio));
        bt_tty_fifo_get(bt_tty.rx,&bt_tty.rx_head,&bt_tty.rx_len,chunk,n);
        taken=true;
        lck_mtx_unlock(&bt_tty_lock);
        error=uiomove((const char *)chunk,(int)n,uio);
        lck_mtx_lock(&bt_tty_lock);
        if(error) break;
    }
    lck_mtx_unlock(&bt_tty_lock);
    /* Room in the FIFO: the owner offers what it held back. */
    if(taken) bt_kick();
    return error;
}
static int bt_tty_write(dev_t dev __unused,struct uio *uio,int ioflag)
{
    unsigned active __attribute__((cleanup(bt_callback_leave)))=bt_callback_enter();
    if(!active)return ENXIO;
    uint8_t chunk[512];
    int error=0;
    while(uio_resid(uio)>0 && !error) {
        uint32_t n=(uint32_t)MIN((user_ssize_t)sizeof(chunk),uio_resid(uio));
        lck_mtx_lock(&bt_tty_lock);
        /* Whole chunks only, so a failed wait leaves the client's data untouched. */
        while(sm8750_bt_tty_write_step(bt_tty.open,bt_tty.closing,bt_tty.boot,(ioflag&IO_NDELAY)!=0,
                                       n,bt_tty.tx_len,BT_TTY_FIFO,&error)==SM8750_BT_TTY_BLOCK) {
            error=msleep(&bt_tty.tx_len,&bt_tty_lock,PZERO|PCATCH,"btwrite",NULL);
            if(error) break;
        }
        lck_mtx_unlock(&bt_tty_lock);
        if(error) break;
        error=uiomove((char *)chunk,(int)n,uio);
        if(error) break;
        lck_mtx_lock(&bt_tty_lock);
        while(bt_tty_io_status()==EAGAIN && !(ioflag&IO_NDELAY)) {
            error=msleep(&bt_tty.tx_len,&bt_tty_lock,PZERO|PCATCH,"btwrite",NULL);
            if(error) break;
        }
        if(!error) error=bt_tty_io_status();
        /* This device has one writer (the daemon's HCI thread); another writer that took the room is reported, not interleaved. */
        if(!error && n>BT_TTY_FIFO-bt_tty.tx_len) error=EIO;
        if(!error) {
            bt_tty_fifo_put(bt_tty.tx,bt_tty.tx_head,&bt_tty.tx_len,chunk,n);
            bt_tty.tx_dirty=true;
        }
        lck_mtx_unlock(&bt_tty_lock);
        if(!error) bt_kick();
    }
    return error;
}
static int bt_tty_select(dev_t dev __unused,int which,void *wql,struct proc *p)
{
    unsigned active __attribute__((cleanup(bt_callback_leave)))=bt_callback_enter();
    if(!active)return 0;
    int ready=0;
    lck_mtx_lock(&bt_tty_lock);
    if(which==FREAD || which==FWRITE) {
        const bool is_write=(which==FWRITE);
        if(sm8750_bt_tty_select_ready(bt_tty.open,bt_tty.closing,bt_tty.boot,is_write,bt_tty.rx_len,bt_tty.tx_len,BT_TTY_FIFO)) {
            ready=1;
        } else if(is_write) {
            bt_tty.wsel_used=true;selrecord(p,&bt_tty.wsel,wql);
        } else {
            bt_tty.rsel_used=true;selrecord(p,&bt_tty.rsel,wql);
        }
    }
    lck_mtx_unlock(&bt_tty_lock);
    return ready;
}
/* Wait up to 1 s (matching BtBringup.h portSend's 1000 ms TX deadline and QbtTty.c TIOCDRAIN) for the H4 queue and GENI wire to drain. */
static int bt_tty_drain_locked(void)
{
    int error=bt_tty_io_status();
    if(error || !bt_tty.tx_dirty) return error;
    uint64_t session=bt_tty.tx_session;
    struct timespec timeout={1,0};
    (void)__atomic_add_fetch(&qbt_transport_drain_waiters,1u,__ATOMIC_RELEASE);
    bt_kick();
    while(bt_tty.tx_dirty && session==bt_tty.tx_session && !error)
        error=msleep(&bt_tty.tx_dirty,&bt_tty_lock,PZERO|PCATCH,"btwire",&timeout);
    (void)__atomic_sub_fetch(&qbt_transport_drain_waiters,1u,__ATOMIC_RELEASE);
    if(session!=bt_tty.tx_session) return bt_tty_io_status();
    return error==EWOULDBLOCK?0:error;
}
static void bt_tty_flush_input_locked(void)
{
    if(bt_tty.rx_len) {
        bt_tty.rx_head=bt_tty.rx_len=0;
        bt_kick();
    }
}
static void bt_tty_flush_output_locked(void)
{
    if(bt_tty.tx_len || bt_tty.tx_dirty) {
        bt_tty.tx_head=bt_tty.tx_len=0;
        bt_tty_cancel_drain();
        bt_tty_wake_writers();
        bt_kick();
    }
}
static int bt_tty_ioctl(dev_t dev __unused,u_long cmd,caddr_t data,int fflag __unused,struct proc *p __unused)
{
    unsigned active __attribute__((cleanup(bt_callback_leave)))=bt_callback_enter();
    if(!active)return ENXIO;
    int error=0;
    lck_mtx_lock(&bt_tty_lock);
    switch((uint32_t)cmd) {
    case BT_TIOCGETA:
        memcpy(data,&bt_tty.termios,sizeof(bt_tty.termios));break;
    case BT_TIOCSETAW: case BT_TIOCSETAF:
        error=bt_tty_drain_locked();
        if(error) break;
        if((uint32_t)cmd==BT_TIOCSETAF) bt_tty_flush_input_locked();
        /* FALLTHROUGH */
    case BT_TIOCSETA:
        /* Recorded for the next TIOCGETA. The line is fixed at 8N1 with RTS/CTS at the speed of the bring-up. */
        memcpy(&bt_tty.termios,data,sizeof(bt_tty.termios));break;
    case BT_IOSSIOSPEED: {
        uint64_t speed;memcpy(&speed,data,sizeof(speed));
        bt_tty.termios.ispeed=bt_tty.termios.ospeed=speed;
        bt_tty_count(3);
        BT_LOG("[bluetooth tty] speed request %llu, line %u",speed,bt_tty.speed);
        break;
    }
    case BT_TIOCFLUSH: {
        int what;memcpy(&what,data,sizeof(what));
        if(!what || (what&FREAD)) bt_tty_flush_input_locked();
        if(!what || (what&FWRITE)) bt_tty_flush_output_locked();
        break;
    }
    case BT_TIOCOUTQ: {int n=(int)bt_tty.tx_len;memcpy(data,&n,sizeof(n));break;}
    case BT_FIONREAD: {int n=(int)bt_tty.rx_len;memcpy(data,&n,sizeof(n));break;}
    case BT_TIOCMGET: {int lines=0x002|0x004|0x020|0x040|0x100;memcpy(data,&lines,sizeof(lines));break;}  /* DTR RTS CTS CAR DSR */
    case BT_TIOCDRAIN:
        error=bt_tty_drain_locked();
        break;
    case BT_TIOCEXCL: case BT_TIOCNXCL: case BT_TIOCMSET: case BT_TIOCMBIS: case BT_TIOCMBIC: case BT_TIOCSDTR: case BT_TIOCCDTR:
    case BT_FIONBIO: case BT_FIOASYNC:
        break;
    default:
        error=ENOTTY;
    }
    lck_mtx_unlock(&bt_tty_lock);
    return error;
}
static const struct cdevsw bt_tty_cdevsw={
    .d_open=bt_tty_open,.d_close=bt_tty_close,.d_read=bt_tty_read,.d_write=bt_tty_write,.d_ioctl=bt_tty_ioctl,
    .d_stop=eno_stop,.d_reset=eno_reset,.d_ttys=NULL,.d_select=bt_tty_select,.d_mmap=eno_mmap,.d_strategy=eno_strat,
    .d_reserved_1=eno_getc,.d_reserved_2=eno_putc,.d_type=0,
};
/* devfs takes nodes once it is ready; the board's worker can start before that. */
static bool bt_tty_make_node(void)
{
    lck_mtx_lock(&bt_tty_lock);
    if (__atomic_load_n(&bt_stopping,__ATOMIC_ACQUIRE)) { lck_mtx_unlock(&bt_tty_lock); return false; }
    if(bt_tty.major<0) {
        bt_tty.major=cdevsw_add(-24,&bt_tty_cdevsw);
        if(bt_tty.major>=0)(void)cdevsw_setkqueueok(bt_tty.major,&bt_tty_cdevsw,0);
    }
    if(bt_tty.major>=0 && !bt_tty.node)
        bt_tty.node=devfs_make_node(makedev(bt_tty.major,0),DEVFS_CHAR,UID_ROOT,GID_WHEEL,0600,BT_TTY_NAME);
    bool made=bt_tty.node!=NULL;
    lck_mtx_unlock(&bt_tty_lock);
    return made;
}
static void bt_tty_node_thread(void *context __unused,wait_result_t result __unused)
{
    unsigned tries=0;
    while(!__atomic_load_n(&bt_stopping,__ATOMIC_ACQUIRE) && !bt_tty_make_node() && ++tries<600) {
        struct timespec pause={0,100*1000*1000};
        (void)msleep(&bt_tty.node_thread,NULL,PZERO,"btnode",&pause);
    }
    BT_LOG("[bluetooth tty] /dev/" BT_TTY_NAME " %s after %u waits",bt_tty.node?"made":"not made",tries);
    __atomic_sub_fetch(&bt_callbacks,1u,__ATOMIC_SEQ_CST);
    thread_terminate(current_thread());
}

static int bt_tty_boot_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int error=0,value;
    bt_tty_count(1);
    lck_mtx_lock(&bt_tty_lock);
    struct timespec timeout={30,0};
    while(bt_tty.boot<0 && !error) error=msleep(&bt_tty.boot,&bt_tty_lock,PZERO|PCATCH,"btboot",&timeout);
    value=bt_tty.boot;
    lck_mtx_unlock(&bt_tty_lock);
    return error?error:SYSCTL_OUT(req,&value,sizeof(value));
}

/* A sandboxed client cannot write sysctls, so reading this value requests startup and waits for the worker's result. */
static int bt_tty_power_on_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int result=0;
    if(req->newptr)return EPERM;
    if(!req->oldptr)return SYSCTL_OUT(req,&result,sizeof(result));
    bt_tty_count(0);
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] BlueTool power request begin");
    result=bt_tty_power_on();
    if(qbt_bt_trace_enabled)BT_LOG("[bluetooth tty] BlueTool power request end error=%d",result);
    return SYSCTL_OUT(req,&result,sizeof(result));
}
static int bt_uptime_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    if(req->newptr)return EPERM;
    uint64_t uptime=qbt_bt_uptime_ms();
    return SYSCTL_OUT(req,&uptime,sizeof(uptime));
}

static int bt_baseline_released;

void qbt_transport_cancel_baseline(void)
{
    lck_mtx_lock(&bt_tty_lock);
    bt_baseline_released=1;
    wakeup(&bt_baseline_released);
    lck_mtx_unlock(&bt_tty_lock);
}

void qbt_transport_wait_for_baseline(void)
{
    lck_mtx_lock(&bt_tty_lock);
    while (!bt_baseline_released)
        (void)msleep(&bt_baseline_released, &bt_tty_lock, PZERO, "btbaseline", NULL);
    lck_mtx_unlock(&bt_tty_lock);
}

static int bt_baseline_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    lck_mtx_lock(&bt_tty_lock);
    const int released = bt_baseline_released;
    lck_mtx_unlock(&bt_tty_lock);
    int error = SYSCTL_OUT(req, &released, sizeof released);
    if (error || !req->newptr) return error;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested != 1) return EINVAL;
    lck_mtx_lock(&bt_tty_lock);
    bt_baseline_released = 1;
    wakeup(&bt_baseline_released);
    lck_mtx_unlock(&bt_tty_lock);
    return 0;
}

/* sm8750-bt-lemask at run time: reads the current value; root writes 0 or 1. bluetoothd sends its LE event mask at HCI start, so a
 * change takes effect at the daemon's next start (or a radio off/on). */
static int bt_lemask_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int value = (int)qbt_bt_lemask;
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested != 0 && requested != 1) return EINVAL;
    qbt_bt_lemask = (uint32_t)requested;
    BT_LOG("Sm8750Bluetooth: bt-lemask1: machdep.sm8750_bt_lemask=%d", requested);
    return 0;
}

void qbt_bt_set_wifi_coex(uint32_t active)
{
    const uint32_t clamped = active ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&qbt_bt_coex_clamp, clamped, __ATOMIC_ACQ_REL);
    if (prev != clamped) {
        BT_LOG("Sm8750Bluetooth: bt-coex: wifi coex -> %u", clamped);
        bt_kick();
    }
}

static int bt_coex_clamp_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int value = (int)__atomic_load_n(&qbt_bt_coex_clamp, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested != 0 && requested != 1) return EINVAL;
    __atomic_store_n(&qbt_bt_coex_clamp, (uint32_t)requested, __ATOMIC_RELEASE);
    BT_LOG("Sm8750Bluetooth: bt-coex: machdep.sm8750_bt_coex_clamp=%d", requested);
    bt_kick();
    return 0;
}

static int bt_le_dedup_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp,arg1,arg2)
    int value = (int)__atomic_load_n(&qbt_bt_le_dedup, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof value);
    if (error || !req->newptr) return error;
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof requested);
    if (error) return error;
    if (requested != 0 && requested != 1) return EINVAL;
    __atomic_store_n(&qbt_bt_le_dedup, (uint32_t)requested, __ATOMIC_RELEASE);
    BT_LOG("Sm8750Bluetooth: bt-dedup: machdep.sm8750_bt_le_dedup=%d", requested);
    bt_kick();
    return 0;
}

/* XNU's node macros make permanent OIDs for kernel startup. Kexts register
 * non-permanent, versioned OIDs at run time and unregister them on stop. */
SYSCTL_DECL(_machdep);
static struct sysctl_oid bt_boot_oid,bt_firmware_oid,bt_power_on_oid,bt_uptime_oid,bt_baseline_oid,bt_lemask_oid;
static struct sysctl_oid bt_coex_clamp_oid,bt_le_dedup_oid;
static bool bt_sysctls_registered;
static void bt_tty_register_oid(struct sysctl_oid *oid,const char *name,int type,
                               sysctl_handler_t handler,const char *format,const char *description)
{
    bzero(oid,sizeof(*oid));
    oid->oid_parent=&sysctl__machdep_children;
    oid->oid_number=OID_AUTO;
    oid->oid_kind=type|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2;
    oid->oid_name=name;
    oid->oid_handler=handler;
    oid->oid_fmt=format;
    oid->oid_descr=description;
    oid->oid_version=SYSCTL_OID_VERSION;
    if(type==CTLTYPE_STRING) {
        oid->oid_arg1=bt_tty.firmware;
        oid->oid_arg2=sizeof(bt_tty.firmware);
    }
    sysctl_register_oid(oid);
}
void qbt_transport_unregister_sysctls(void)
{
    if(!bt_sysctls_registered)return;
    __atomic_store_n(&bt_stopping,1u,__ATOMIC_SEQ_CST);
    wakeup(&bt_tty.node_thread);
    lck_mtx_lock(&bt_tty_lock);
    bt_tty.boot=bt_tty.power_result=ENXIO;
    bt_tty.power_pending=bt_tty.open=bt_tty.closing=false;
    bt_tty_cancel_drain();
    wakeup(&bt_tty.boot);
    wakeup(&bt_tty.closing);
    wakeup(&bt_tty.power_pending);
    bt_tty_wake_readers();
    bt_tty_wake_writers();
    lck_mtx_unlock(&bt_tty_lock);
    /* Unregistration waits for active handlers; do not hold bt_tty_lock. */
    sysctl_unregister_oid(&bt_le_dedup_oid);
    sysctl_unregister_oid(&bt_coex_clamp_oid);
    sysctl_unregister_oid(&bt_lemask_oid);
    sysctl_unregister_oid(&bt_power_on_oid);
    sysctl_unregister_oid(&bt_firmware_oid);
    sysctl_unregister_oid(&bt_boot_oid);
    if(qbt_bt_trace_enabled)sysctl_unregister_oid(&bt_uptime_oid);
    if(qbt_bt_wait_baseline)sysctl_unregister_oid(&bt_baseline_oid);
    bt_sysctls_registered=false;
    while (__atomic_load_n(&bt_callbacks,__ATOMIC_SEQ_CST)) {
        struct timespec pause={0,10000000};
        (void)msleep(&bt_callbacks,NULL,PZERO,"btclose",&pause);
    }
    if (bt_tty.node) { devfs_remove(bt_tty.node); bt_tty.node=NULL; }
    if (bt_tty.major>=0) {
        if (cdevsw_remove(bt_tty.major,&bt_tty_cdevsw)<0)
            BT_LOG("[bluetooth tty] cannot remove major %d",bt_tty.major);
        bt_tty.major=-1;
    }
    bzero(&bt_ops,sizeof(bt_ops));
    lck_mtx_destroy(&bt_tty_lock,bt_tty_grp);
    lck_grp_free(bt_tty_grp);
    bt_tty_grp=NULL;
}

int qbt_transport_init(const struct qbt_transport_ops *ops)
{
    if(!ops || !ops->wake || !ops->power)return EINVAL;
    /* Claim before taking the lock: a second start must not initialize an
     * already live mutex, even while the first start is still publishing. */
    if(__atomic_exchange_n(&bt_tty_init_claimed,1u,__ATOMIC_ACQUIRE))return EALREADY;
    bt_tty_grp=lck_grp_alloc_init("unixnu.bt.tty",LCK_GRP_ATTR_NULL);
    if(!bt_tty_grp) {
        __atomic_store_n(&bt_tty_init_claimed,0u,__ATOMIC_RELEASE);
        return ENOMEM;
    }
    lck_mtx_init(&bt_tty_lock,bt_tty_grp,LCK_ATTR_NULL);
    BT_LOG("Sm8750Bluetooth: bt-mutexfix1: transport lock initialized before publication");
    lck_mtx_lock(&bt_tty_lock);
    bt_ops=*ops;
    bool start=!bt_tty.node_thread;bt_tty.node_thread=true;
    lck_mtx_unlock(&bt_tty_lock);
    bt_tty_register_oid(&bt_boot_oid,"sm8750_bt_boot",CTLTYPE_INT,bt_tty_boot_sysctl,"I","WCN7850 kernel bring-up result");
    bt_tty_register_oid(&bt_firmware_oid,"sm8750_bt_firmware",CTLTYPE_STRING,sysctl_handle_string,"A","WCN7850 firmware build label");
    bt_tty_register_oid(&bt_power_on_oid,"sm8750_bt_power_on",CTLTYPE_INT,bt_tty_power_on_sysctl,"I","WCN7850 startup request");
    bt_tty_register_oid(&bt_lemask_oid, "sm8750_bt_lemask", CTLTYPE_INT|CTLFLAG_WR, bt_lemask_sysctl, "I",
                        "OR LE Data Length Change and PHY Update Complete into the host LE event mask (0 off, 1 on)");
    bt_tty_register_oid(&bt_coex_clamp_oid, "sm8750_bt_coex_clamp", CTLTYPE_INT|CTLFLAG_WR, bt_coex_clamp_sysctl, "I",
                        "Clamp LE scan duty cycle via BtCoex.h for 2.4 GHz coex (0 off, 1 on)");
    bt_tty_register_oid(&bt_le_dedup_oid, "sm8750_bt_le_dedup", CTLTYPE_INT|CTLFLAG_WR, bt_le_dedup_sysctl, "I",
                        "Force filter_duplicates=1 on LE scan enable 0x200c/0x2042 (0 off, 1 on)");
    if(qbt_bt_trace_enabled)
        bt_tty_register_oid(&bt_uptime_oid,"sm8750_bt_uptime_ms",CTLTYPE_QUAD,bt_uptime_sysctl,"Q","BT observation monotonic milliseconds");
    if(qbt_bt_wait_baseline)
        bt_tty_register_oid(&bt_baseline_oid, "sm8750_bt_reset_baseline", CTLTYPE_INT|CTLFLAG_WR, bt_baseline_sysctl, "I",
                            "Release the BT diagnostic startup gate after the host saves its baseline");
    bt_sysctls_registered=true;
    BT_LOG("Sm8750Bluetooth: bt-path2: runtime sysctls registered");
    if(start) {
        if(bt_tty_make_node()) {
            BT_LOG("[bluetooth tty] /dev/" BT_TTY_NAME " made immediately (major %d)",bt_tty.major);
        } else {
            thread_t thread=THREAD_NULL;
            __atomic_add_fetch(&bt_callbacks,1u,__ATOMIC_SEQ_CST);
            if(kernel_thread_start(bt_tty_node_thread,NULL,&thread)==KERN_SUCCESS)thread_deallocate(thread);
            else __atomic_sub_fetch(&bt_callbacks,1u,__ATOMIC_SEQ_CST);
        }
    }
    return 0;
}

/* Called by the UART owner after each power transition: 0 after a complete bring-up (with the UART speed it configured),
 * else errno. */
void qbt_transport_power_result(bool enabled,int error,const char *firmware,uint32_t speed)
{
    (void)bt_tty_make_node();
    lck_mtx_lock(&bt_tty_lock);
    if(firmware) strlcpy(bt_tty.firmware,firmware,sizeof(bt_tty.firmware));
    if(enabled && !error){bt_tty.speed=speed;if(!bt_tty.open)bt_tty_termios_default();}
    bt_tty.boot=error?error:enabled?0:ENETDOWN;
    if(!enabled || error) {
        bt_tty.rx_head=bt_tty.rx_len=bt_tty.tx_head=bt_tty.tx_len=0;
        bt_tty_cancel_drain();
        if(!bt_tty.open && bt_tty.closing) {
            bt_tty.closing=false;
            wakeup(&bt_tty.closing);
        }
    }
    bt_tty.power_pending=false;bt_tty.power_result=error;
    BT_LOG("[bluetooth tty] power=%u error=%d firmware=%s speed=%u",enabled,error,firmware?firmware:"",speed);
    wakeup(&bt_tty.boot);
    wakeup(&bt_tty.power_pending);
    /* Blocked clients observe the new state on their next pass. */
    bt_tty_wake_readers();bt_tty_wake_writers();
    lck_mtx_unlock(&bt_tty_lock);
    bt_kick();
}
void qbt_transport_boot_result(int error,const char *firmware,uint32_t speed)
{
    qbt_transport_power_result(true,error,firmware,speed);
}
