#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
int main(void) {@autoreleasepool {
  MTLDepthStencilDescriptor *d=[MTLDepthStencilDescriptor new];
  d.depthCompareFunction = MTLCompareFunctionLess;
  d.depthWriteEnabled=YES;
  printf("compare=%lu write=%d\n",(unsigned long)d.depthCompareFunction,d.depthWriteEnabled);
  for(int i=0;i<2;i++){
    MTLStencilDescriptor *s=i?d.backFaceStencil:d.frontFaceStencil;
    printf("face=%d present=%d compare=%lu fail=%lu depthFail=%lu pass=%lu read=%x write=%x\n",i,s!=nil,(unsigned long)s.stencilCompareFunction,(unsigned long)s.stencilFailureOperation,(unsigned long)s.depthFailureOperation,(unsigned long)s.depthStencilPassOperation,s.readMask,s.writeMask);
  }
}}
