#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
int main(void) {
    CGDirectDisplayID d=CGMainDisplayID();
    uint32_t limit=CGDisplayGammaTableCapacity(d),n=0;
    printf("main=%u capacity=%u ",d,limit);
    if (!limit || limit>131072) return 2;
    float *data=calloc(limit*3,sizeof(float));
    if(!data)return 3;
    CGError rc=CGGetDisplayTransferByTable(d,limit,data,data+limit,data+2*limit,&n);
    float err=0;
    if(rc==0 && n>=2 && n<=limit)
        for(unsigned i=0;i<n;i++) for(unsigned ch=0;ch<3;ch++)
           err=fmaxf(err,fabsf(data[limit*ch+i]-(float)i/(n-1)));
    printf("rc=%d n=%u identity_error=%g lo=%g hi=%g\n",rc,n,err,data[0],n?data[n-1]:0.0f);
    free(data);
    return rc;
}
