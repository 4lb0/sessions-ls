/* prompts.c — APPROVAL_RE / QUESTION_RE without a regex engine.
 *
 * Both patterns are ASCII case-insensitive; the caller lowercases the prompt
 * with sl_ascii_lower() (UTF-8 bytes >= 0x80 are untouched, so the literal
 * "❯" still matches). */

#include "common.h"

#include <string.h>

static bool is_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
           c == '\v';
}

static bool starts_with(const char *p, const char *lit)
{
    return strncmp(p, lit, strlen(lit)) == 0;
}

bool sl_is_approval(const char *h)
{
    static const char *want[] = {"proceed", "allow", "run", "make", "execute",
                                 NULL};
    const char *p;
    int i;

    if (!h)
        return false;
    if (strstr(h, "permission required"))
        return true;
    /* Do you want to (?:proceed|allow|run|make|execute) */
    p = h;
    while ((p = strstr(p, "do you want to ")) != NULL) {
        const char *q = p + strlen("do you want to ");
        for (i = 0; want[i]; i++) {
            if (starts_with(q, want[i]))
                return true;
        }
        p = q;
    }
    /* Allow (?:once|always|this) */
    p = h;
    while ((p = strstr(p, "allow ")) != NULL) {
        const char *q = p + 6;
        if (starts_with(q, "once") || starts_with(q, "always") ||
            starts_with(q, "this"))
            return true;
        p = q;
    }
    /* ❯\s*1[.)]\s*Yes */
    p = h;
    while ((p = strstr(p, "\xe2\x9d\xaf")) != NULL) {
        const char *q = p + 3;
        while (is_ws(*q))
            q++;
        if (*q == '1') {
            q++;
            if (*q == '.' || *q == ')') {
                q++;
                while (is_ws(*q))
                    q++;
                if (starts_with(q, "yes"))
                    return true;
            }
        }
        p = q;
    }
    if (strstr(h, "(y/n)") || strstr(h, "[y/n]"))
        return true;
    return false;
}

bool sl_is_question(const char *h)
{
    if (!h)
        return false;
    return strstr(h, "enter to select") != NULL ||
           strstr(h, "enter submit") != NULL ||
           strstr(h, "type your own answer") != NULL;
}
