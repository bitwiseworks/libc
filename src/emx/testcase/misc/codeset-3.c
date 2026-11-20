#include <stdio.h>
#include <locale.h>
#include <langinfo.h>
#include <iconv.h>
#include <errno.h>
#include <string.h>

int main(void)
{
    const char *pszLocale = setlocale(LC_CTYPE, "");
    const char *pszCodeset;
    iconv_t cd;

    if (!pszLocale)
    {
        printf("setlocale failed: %s\n", strerror(errno));
        return 1;
    }

    pszCodeset = nl_langinfo(CODESET);
    printf("Locale: %s\nCodepage: %s\n", pszLocale, pszCodeset);

    cd = iconv_open("UTF-8", pszCodeset);
    if (cd == (iconv_t)-1)
    {
        printf("iconv_open failed: %s\n", strerror(errno));
        return 1;
    }
    printf("iconv_open(UTF-8, %s): OK\n", pszCodeset);
    iconv_close(cd);
    return 0;
}
