#ifndef SHA384_H
#define SHA384_H

void HAL_SHA512_Init(void);
void HAL_SHA384_Init(void);
void HAL_SHA384_Update(const unsigned char *input, size_t ilen);
void HAL_SHA384_Final(unsigned char *output);

#endif /* SHA384_H */