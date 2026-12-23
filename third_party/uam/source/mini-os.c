#include <stdio.h>
#include <stdlib.h>
#include "util/os_misc.h"
#include "uam_log.h"

/* gow3 (A352): see uam_log.h */
static __thread FILE *s_log_file;

FILE *uam_log_file(void)
{
	return s_log_file ? s_log_file : stderr;
}

void uam_set_log_file(FILE *file)
{
	s_log_file = file;
}

void os_log_message(const char *message)
{
	fputs(message, uam_log_file());
}

const char* os_get_option(const char *name)
{
	return NULL;
}
