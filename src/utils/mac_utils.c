#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>

#include "utils.h"
#include "mac_utils.h"

// Used as a filler where a value is required but not used functionally
const struct dawn_mac dawn_mac_null = { .u8 = {0,0,0,0,0,0} };

// source: https://elixir.bootlin.com/linux/v4.9/source/lib/hexdump.c#L28
// based on: hostapd src/utils/common.c
int hwaddr_aton(const char* txt, uint8_t* addr) {
    int i;

    // Callers pass blobmsg_data() of optional message fields, which is NULL
    // when the field is missing
    if (txt == NULL)
        return -1;

    for (i = 0; i < ETH_ALEN; i++) {
        int a = 0;
        char ch = *txt++;

        if ((ch >= '0') && (ch <= '9'))
            a = ch - '0';
        else if ((ch >= 'a') && (ch <= 'f'))
            a = ch - 'a' + 10;
        else if ((ch >= 'A') && (ch <= 'F'))
            a = ch - 'A' + 10;
        else
            return -1;

        ch = *txt++;
        a *= 16;

        if ((ch >= '0') && (ch <= '9'))
            a += ch - '0';
        else if ((ch >= 'a') && (ch <= 'f'))
            a += ch - 'a' + 10;
        else if ((ch >= 'A') && (ch <= 'F'))
            a += ch - 'A' + 10;
        else
            return -1;

        *addr++ = a;

        if (i != (ETH_ALEN - 1) && *txt++ != ':')
            return -1;
    }

    // Reject trailing characters, e.g. "aa:bb:cc:dd:ee:ff00"
    if (*txt != '\0')
        return -1;

    return 0;
}

struct dawn_mac str2mac(char* s)
{
    // Return something testable if parsing fails
    struct dawn_mac tmp_mac = { .u8 = {0,0,0,0,0,0} };

    // hwaddr_aton() rejects trailing characters and over-long fields, which
    // sscanf() accepted. Trim trailing whitespace so a MAC file line with a
    // newline still parses, then require an exact match.
    char buf[24];
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        n--;

    if (n < sizeof(buf)) {
        memcpy(buf, s, n);
        buf[n] = '\0';
        if (hwaddr_aton(buf, tmp_mac.u8) == 0)
            return tmp_mac;
    }

    return tmp_mac;
}


