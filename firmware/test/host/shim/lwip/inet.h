#pragma once
#include <arpa/inet.h>
static inline char *inet_ntoa_r(struct in_addr a, char *buf, int len)
{
    return (char *)inet_ntop(AF_INET, &a, buf, (socklen_t)len);
}
