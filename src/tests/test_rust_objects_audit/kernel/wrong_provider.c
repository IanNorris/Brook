/* A memcpy from the wrong object. */
void* memcpy(void* destination, const void* source, unsigned long count)
{
    unsigned char* to = destination;
    const unsigned char* from = source;
    while (count--) *to++ = *from++;
    return destination;
}
