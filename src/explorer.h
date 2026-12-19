#ifndef SP_EXPLORER_H
#define SP_EXPLORER_H

/* Default block explorer for a coin symbol (case-insensitive), or NULL when
 * the coin has no default. The returned string is static. */
const char *sp_explorer_default_url(const char *symbol);

/* True when url is an absolute http:// or https:// URL with a non-empty
 * authority and no whitespace, control or HTML/JS delimiter characters.
 * Used to reject javascript:/data: URLs before they can reach an href. */
int sp_explorer_url_valid(const char *url);

#endif /* SP_EXPLORER_H */
