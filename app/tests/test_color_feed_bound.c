#include "fpv_feed.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
int main(void)
{
    /* A full PAL BMP24 must survive the production ring without truncation. */
    size_t n=54+720U*576*3;unsigned char *bmp=malloc(n);assert(bmp);
    memset(bmp,0x5a,n);bmp[0]='B';bmp[1]='M';
    struct fpv_feed feed;struct fpv_feed_meta m={.width=720,.height=576};
    assert(!fpv_feed_init(&feed));assert(!fpv_feed_publish(&feed,&m,bmp,n));
    uint64_t c=0,d=0;struct fpv_feed_frame *f=NULL;
    assert(fpv_feed_next(&feed,&c,0,0,&f,&d)==1);
    assert(f->size==n&&!memcmp(f->data,bmp,n));
    fpv_feed_release(&feed,f);fpv_feed_destroy(&feed);free(bmp);
    puts("PASS PAL BMP24 network frame bound");
}
