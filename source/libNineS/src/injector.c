#include <max/log.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>

#include "../include/injector.h"
#include "ps5/klog.h"
#include <ps5/kernel.h>

static pthread_mutex_t g_inject_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Scoped reference-counted PTRACE_AUTHID for the inject_elf() window via
 * max_ptrace_auth_acquire/release so concurrent ptrace users inside daemon
 * never clobber each other's saved authid.
 */


int __attribute__((section(".stager_shellcode$1")))  stager(SCEFunctions* functions)
{
    pthread_t thread;
    functions->pthread_create_ptr(&thread, 0, (void *(*)(void *)) functions->elf_main, functions->payload_args);

    asm("int3");

    return 0;
}

//
// Just used to calculate stager size
//
int __attribute__((section(".stager_shellcode$2"))) stager_end()
{
    return 0;
}

//
// Poor man function size counter, temp stuff
//
uint32_t get_shellcode_size()
{
    uintptr_t start = (uintptr_t)&stager;
    uintptr_t end = (uintptr_t)&stager_end;
    if (end <= start || (end - start) > 4096)
    {
        return 0;
    }
    return (uint32_t)(end - start);
}


//
// Init all remote function pointers needed for injection
//
static int init_remote_function_pointers(pid_t pid, SCEFunctions *funcs)
{
    char nid[12] = {0};

    nid_encode("pthread_create", nid);
    intptr_t remote_pthread_create = pt_resolve(pid, nid);
    if (!remote_pthread_create)
    {
        LOG_ERROR("[-] Failed to resolve pthread_create in PID %d", pid);
        return -1;
    }

    nid_encode("sceKernelDebugOutText", nid);
    funcs->sceKernelDebugOutText = (void*) pt_resolve(pid, nid);
    funcs->pthread_create_ptr = (void*) remote_pthread_create;
    return 0;
}


int inject_elf(pid_t pid, void* elf)
{
    int status = true;
    int ptrace_auth_acquired = 0;
    int attached = 0;
    bool stager_invoked = false;
    intptr_t args = 0;
    uint64_t bootstrap = 0;
    uint64_t sce_ptr_mem = 0;
    SCEFunctions sce_functions = {0};
    uint64_t shellcode_size = get_shellcode_size();

    LOG_DEBUG("[+] Elevating for ptrace (PTRACE_AUTHID)...[+]");

    if (pid <= 1 || elf == NULL || shellcode_size == 0)
    {
        LOG_ERROR("[-] invalid args pid=%d elf=%p shellcode_size=%llu",
                  (int)pid, elf, (unsigned long long)shellcode_size);
        return false;
    }

    pthread_mutex_lock(&g_inject_mutex);

    if (!max_ptrace_auth_acquire())
    {
        LOG_ERROR("[-] inject: max_ptrace_auth_acquire failed");
        status = false;
        goto exit;
    }
    ptrace_auth_acquired = 1;

    if (pt_attach(pid) < 0)
    {
        LOG_ERROR("Error attaching into PID: %d errno=%d", pid, errno);
        status = false;
        goto exit;
    }

    LOG_DEBUG("[+] Attached to %d! [+]", pid);
    attached = 1;

    if (init_remote_function_pointers(pid, &sce_functions) != 0)
    {
        status = false;
        goto detach;
    }

    LOG_DEBUG("[+] Loading ELF on %d...[+]", pid);
    /* Crash window: remote mmap/mprotect via pt_syscall while ShellUI is stopped. */
    intptr_t entry = elfldr_load(pid, (uint8_t*) elf);

    if (entry <= 0)
    {
        LOG_ERROR("[-] Failed to load ELF! [-]");
        status = false;
        goto detach;
    }
    LOG_DEBUG("[+] elfldr_load ok entry=%#lx", (unsigned long)entry);

    LOG_DEBUG("[+] Allocating payload args on %d...[+]", pid);
    args = elfldr_payload_args(pid);
    LOG_DEBUG("[+] ELF entrypoint: %#02lx [+]\n[+] Payload Args: %#02lx [+]", entry, args);
    if (args <= 0)
    {
        LOG_ERROR("[-] Failed to allocate payload args! [-]");
        args = 0;
        status = false;
        goto detach;
    }

    //
    // Copy shellcode thread parameters & boot code
    //
    sce_functions.elf_main = (void*) entry;
    sce_functions.payload_args = (void*) args;

    bootstrap = pt_mmap(pid, 0, shellcode_size, PROT_READ|PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);

    /* MAP_FAILED is (void*)-1; also reject NULL. (kylin-core) */
    if (!bootstrap || bootstrap == (uint64_t)-1)
    {
        LOG_ERROR("Unable to allocate bootstrap code, injection aborted!");
        bootstrap = 0;
        status = false;
        goto detach;
    }

    //
    // Make it executable
    //
    if (kernel_mprotect(pid, bootstrap, shellcode_size, PROT_EXEC|PROT_WRITE|PROT_READ) != 0)
    {
        LOG_ERROR("[-] bootstrap mprotect failed pid=%d addr=%#lx",
                    pid, (unsigned long)bootstrap);
        status = false;
        goto detach;
    }
    if (pt_copyin(pid, stager, bootstrap, shellcode_size) != 0)
    {
        LOG_ERROR("[-] bootstrap copyin failed pid=%d addr=%#lx",
                    pid, (unsigned long)bootstrap);
        status = false;
        goto detach;
    }

    LOG_DEBUG("[+] Bootstrap code allocated at %#02lx [+]", bootstrap);
    //
    // Write the sce functions data
    //
    sce_ptr_mem = pt_mmap(pid, 0, sizeof(sce_functions), PROT_READ|PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (!sce_ptr_mem || sce_ptr_mem == (uint64_t)-1)
    {
        LOG_ERROR("[-] sce_functions mmap failed pid=%d", pid);
        sce_ptr_mem = 0;
        status = false;
        goto detach;
    }
    if (pt_copyin(pid, &sce_functions, sce_ptr_mem, sizeof(SCEFunctions)) != 0)
    {
        LOG_ERROR("[-] sce_functions copyin failed pid=%d", pid);
        status = false;
        goto detach;
    }

    LOG_DEBUG("[+] Triggering entrypoint... [+]");
    //
    // Call until hit a breakpoint (stager ends with int3; pt_call2 waits)
    //
    stager_invoked = true;
    if (pt_call2(pid, bootstrap, sce_ptr_mem, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL) == -1)
    {
        LOG_ERROR("[-] pt_call2 failed pid=%d errno=%d", pid, errno);
        status = false;
        goto detach;
    }

detach:
    if (!status && attached)
    {
        /* Only unmap bootstrap/sce_ptr_mem if the stager was never entered;
         * if pt_call2 failed mid-stager, leaving the page mapped avoids
         * unmapping executable code out from under a resumed tracee. */
        if (!stager_invoked)
        {
            if (sce_ptr_mem)
                (void)pt_munmap(pid, sce_ptr_mem, sizeof(sce_functions));
            if (bootstrap)
                (void)pt_munmap(pid, bootstrap, shellcode_size);
        }
        if (args > 0)
            (void)pt_munmap(pid, args, PAGE_SIZE);
    }
    if (attached)
    {
        if (pt_detach(pid, 0) != 0)
        {
            LOG_ERROR("[-] pt_detach failed pid=%d errno=%d", pid, errno);
        }
    }

    LOG_DEBUG("[+] ELF injection finished! [+]");
    LOG_DEBUG("[+] Detached [+]");
exit:
    if (ptrace_auth_acquired)
    {
        max_ptrace_auth_release();
        LOG_DEBUG("[+] inject: released ptrace authid [+]");
    }
    pthread_mutex_unlock(&g_inject_mutex);
    return status;
}
