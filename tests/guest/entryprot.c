// SPDX-License-Identifier: GPL-3.0-or-later

// Making a read-only memory entry from a code page must leave the owner's
// original page executable. Returning to this function exercises that mapping.
#include <mach/mach.h>
#include <ptrauth.h>
#include <stdio.h>

int main(void) {
  mach_port_t entry = MACH_PORT_NULL;
  memory_object_size_t size = vm_page_size;
  uintptr_t pc = (uintptr_t)ptrauth_strip(&main, ptrauth_key_function_pointer);
  uintptr_t page = pc & ~(uintptr_t)(size - 1);
  kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &size, page, VM_PROT_READ, &entry, MACH_PORT_NULL);
  if (kr != KERN_SUCCESS) {
    printf("FAILED: code entry %d\n", kr);
    return 1;
  }
  mach_port_deallocate(mach_task_self(), entry);
  printf("done\n");
  return 0;
}
