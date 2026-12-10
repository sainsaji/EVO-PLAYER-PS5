#ifndef EVO_WEBSUB_STORE_H
#define EVO_WEBSUB_STORE_H

int evo_websub_db_get(const char *key, char *out, int cap);
void evo_websub_db_put(const char *key, const char *path);

/* Caller coordinates with any download that might be writing the subtitle. */
int evo_websub_db_delete(const char *path);

#endif
