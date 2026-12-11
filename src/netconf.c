#include "ipc.h"
#include <ctype.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NC "urn:ietf:params:xml:ns:netconf:base:1.0"
#define BASE "urn:ietf:params:netconf:base:1.0"
#define MODEL "urn:optical:modem"
#define END "]]>]]>"
#define FRAME_MAX 65536

static int frame(char *buf)
{
    size_t n = 0;
    for (int c; (c = getchar()) != EOF;) {
        if (n == FRAME_MAX || !c) return -1;
        buf[n++] = (char)c;
        if (n >= 6 && !memcmp(buf+n-6, END, 6)) {
            buf[n-6] = 0;
            return 1;
        }
    }
    return n || ferror(stdin) ? -1 : 0;
}

static int named(xmlNodePtr n, const char *ns, const char *name)
{
    return n && n->type == XML_ELEMENT_NODE && n->ns &&
        xmlStrEqual(n->ns->href, BAD_CAST ns) && xmlStrEqual(n->name, BAD_CAST name);
}

static xmlNodePtr only(xmlNodePtr parent, const char *ns, const char *name)
{
    xmlNodePtr n = xmlFirstElementChild(parent);
    return named(n, ns, name) && !xmlNextElementSibling(n) ? n : NULL;
}

static int empty(xmlNodePtr n)
{
    if (!n || n->properties || xmlFirstElementChild(n)) return 0;
    xmlChar *v = xmlNodeGetContent(n);
    int ok = v && strspn((char *)v, " \r\n\t") == strlen((char *)v);
    xmlFree(v);
    return ok;
}

static int client_hello(xmlNodePtr root)
{
    if (!named(root, NC, "hello")) return 0;
    xmlNodePtr caps = only(root, NC, "capabilities");
    if (!caps) return 0;
    for (xmlNodePtr n = xmlFirstElementChild(caps); n; n = xmlNextElementSibling(n)) {
        if (!named(n, NC, "capability")) continue;
        xmlChar *v = xmlNodeGetContent(n);
        int base = xmlStrEqual(v, BAD_CAST BASE);
        xmlFree(v);
        if (base) return 1;
    }
    return 0;
}

static const char *get_data(char *body, size_t cap, int state)
{
    struct sample s;
    if (ipc_sample(&s)) return "operation-failed";
    char alarms[256] = "";
    if (state) snprintf(alarms, sizeof(alarms),
        "<alarms><link-loss>%s</link-loss><register-error>%s</register-error>"
        "<transitions>%u</transitions><irq-observed>%u</irq-observed></alarms>",
        s.alarms & OM_LOS ? "true" : "false",
        s.alarms & OM_IO_ERROR ? "true" : "false", s.events, s.observed);
    snprintf(body, cap, "<data><modem xmlns=\"%s\"><line-rate>%u</line-rate>"
        "<modulation>%s</modulation><first-slot>%u</first-slot><slot-count>%u</slot-count>"
        "%s</modem></data>", MODEL, s.rate, s.modulation == 4 ? "qpsk" : "qam16",
        s.first, s.slots, alarms);
    return NULL;
}

static const char *edit(xmlNodePtr op)
{
    xmlNodePtr target = NULL, config = NULL;
    for (xmlNodePtr n = xmlFirstElementChild(op); n; n = xmlNextElementSibling(n)) {
        if (named(n, NC, "target") && !target) target = n;
        else if (named(n, NC, "config") && !config) config = n;
        else return "operation-not-supported";
    }
    if (!target || !config) return "missing-element";
    if (target->properties || config->properties || !empty(only(target, NC, "running")))
        return "operation-not-supported";
    xmlNodePtr modem = only(config, MODEL, "modem");
    if (!modem || modem->properties) return "unknown-element";
    const char *names[] = {"line-rate","modulation","first-slot","slot-count"};
    char values[4][16] = {"-", "-", "-", "-"};
    unsigned seen = 0;
    for (xmlNodePtr n = xmlFirstElementChild(modem); n; n = xmlNextElementSibling(n)) {
        size_t i = 0;
        while (i < 4 && !named(n, MODEL, names[i])) ++i;
        if (i == 4) return "unknown-element";
        if (n->properties) return "operation-not-supported";
        if ((seen & (1u << i)) || xmlFirstElementChild(n)) return "invalid-value";
        seen |= 1u << i;
        xmlChar *v = xmlNodeGetContent(n);
        om_word num;
        int valid = v && (i == 1 ? xmlStrEqual(v, BAD_CAST "qpsk") ||
                                    xmlStrEqual(v, BAD_CAST "qam16") :
                                    !parse_word((char *)v, &num));
        if (valid && i == 1) strcpy(values[i], (char *)v);
        if (valid && i != 1) snprintf(values[i], sizeof(values[i]), "%u", num);
        xmlFree(v);
        if (!valid) return "invalid-value";
    }
    if (!seen) return "missing-element";
    char command[96], reply[OM_LINE];
    snprintf(command, sizeof(command), "set %s %s %s %s", values[0], values[1], values[2], values[3]);
    if (ipc_request(command, reply)) return "operation-failed";
    if (!strcmp(reply, "OK")) return NULL;
    return !strcmp(reply, "ERR invalid-value") ? "invalid-value" : "operation-failed";
}

static int rpc(xmlNodePtr root)
{
    if (!named(root, NC, "rpc")) return -1;
    xmlChar *id = xmlGetNoNsProp(root, BAD_CAST "message-id");
    if (!id) return -1;
    xmlChar *escaped = xmlEncodeSpecialChars(root->doc, id);
    xmlFree(id);
    if (!escaped) return -1;
    const char *err = NULL;
    char body[1024] = "<ok/>";
    int close_session = 0;
    xmlNodePtr op = xmlFirstElementChild(root);
    if (!op || xmlNextElementSibling(op)) err = "malformed-message";
    else if (op->properties) err = "operation-not-supported";
    else if (named(op, NC, "get") && empty(op)) err = get_data(body, sizeof(body), 1);
    else if (named(op, NC, "get-config")) {
        xmlNodePtr source = only(op, NC, "source");
        if (source && !source->properties && empty(only(source, NC, "running")))
            err = get_data(body, sizeof(body), 0);
        else err = "operation-not-supported";
    } else if (named(op, NC, "edit-config")) err = edit(op);
    else if (named(op, NC, "close-session") && empty(op)) close_session = 1;
    else err = "operation-not-supported";
    if (err) snprintf(body, sizeof(body), "<rpc-error><error-type>application</error-type>"
        "<error-tag>%s</error-tag><error-severity>error</error-severity></rpc-error>", err);
    printf("<rpc-reply xmlns=\"%s\" message-id=\"%s\">%s</rpc-reply>" END, NC, escaped, body);
    xmlFree(escaped);
    return fflush(stdout) ? -1 : close_session;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    printf("<hello xmlns=\"%s\"><capabilities><capability>%s</capability>"
        "<capability>urn:ietf:params:netconf:capability:writable-running:1.0</capability>"
        "<capability>" MODEL "?module=optical-modem&amp;revision=2026-12-10</capability>"
        "</capabilities><session-id>%ld</session-id></hello>" END, NC, BASE, (long)getpid());
    if (fflush(stdout)) return 1;
    char buf[FRAME_MAX+1];
    int hello = 0, rc;
    while ((rc = frame(buf)) > 0) {
        if (strstr(buf, "<!DOCTYPE")) { rc = -1; break; }
        xmlDocPtr doc = xmlReadMemory(buf, (int)strlen(buf), "session.xml", "UTF-8",
            XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
        if (!doc || doc->intSubset || doc->extSubset) {
            xmlFreeDoc(doc); rc = -1; break;
        }
        xmlNodePtr root = xmlDocGetRootElement(doc);
        int result = hello ? rpc(root) : (client_hello(root) ? 0 : -1);
        hello = 1;
        xmlFreeDoc(doc);
        if (result) { rc = result < 0 ? -1 : 0; break; }
    }
    xmlCleanupParser();
    return rc < 0;
}
