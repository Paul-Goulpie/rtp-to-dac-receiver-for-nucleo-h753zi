#include "web_api.h"

/* WEB_PAGE_FILE is given by the Makefile */
__asm__(".section .rodata.web_page, \"a\"\n"
        ".balign 4\n"
        ".global web_page\n"
        "web_page:\n"
        ".incbin \"" WEB_PAGE_FILE "\"\n"
        ".global web_page_end\n"
        "web_page_end:\n"
        ".previous\n");
