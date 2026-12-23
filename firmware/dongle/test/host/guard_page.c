/* A buffer whose end touches a page nobody may read or write (own file: windows.h and lwIP do not mix). */
#include <windows.h>
#include <stdint.h>
uint8_t *guarded_buffer(size_t size)
{
    uint8_t *p = VirtualAlloc(NULL, 2 * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DWORD old;
    if (!p || size > 4096 || !VirtualProtect(p + 4096, 4096, PAGE_NOACCESS, &old)) ExitProcess(99);
    return p + 4096 - size;
}
