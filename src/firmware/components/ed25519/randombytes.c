#include "esp_random.h"

void randombytes(unsigned char *p, unsigned long long n);
void randombytes(unsigned char *p, unsigned long long n);

void randombytes(unsigned char *p, unsigned long long n)
{
    esp_fill_random(p, (size_t)n);
}
