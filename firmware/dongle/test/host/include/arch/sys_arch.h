/* Host test: lwIP's OS types, never used at run time (tcpip_callback is a stub that runs the call directly). */
#ifndef HOST_SYS_ARCH_H
#define HOST_SYS_ARCH_H
typedef int sys_sem_t;
typedef int sys_mutex_t;
typedef int sys_mbox_t;
typedef int sys_thread_t;
#define sys_mbox_valid(m) 0
#define sys_mbox_set_invalid(m)
#define sys_sem_valid(s) 0
#define sys_sem_set_invalid(s)
#define sys_mutex_valid(m) 0
#define sys_mutex_set_invalid(m)
#endif
