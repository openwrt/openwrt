#include <stdint.h>
typedef struct { uint32_t unused[32]; } md5_ctx_t;
int md5sum(const char *file, void *out);
void md5_begin(md5_ctx_t *ctx);
void md5_hash(const void *data, unsigned int length, md5_ctx_t *ctx);
void md5_end(void *out, md5_ctx_t *ctx);
