/* Built as runtime.cpp.obj: the provider the audit requires for mem* routines. */
void* memcpy(void* destination, const void* source, unsigned long count);

void* memset(void* destination, int value, unsigned long count)
{
    unsigned char* bytes = destination;
    while (count--) *bytes++ = (unsigned char)value;
    return destination;
}

#ifndef WITHOUT_MEMCPY
void* memcpy(void* destination, const void* source, unsigned long count)
{
    unsigned char* to = destination;
    const unsigned char* from = source;
    while (count--) *to++ = *from++;
    return destination;
}
#endif

void* memmove(void* destination, const void* source, unsigned long count)
{
    return memcpy(destination, source, count);
}
