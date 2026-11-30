#define _GNU_SOURCE
#include "mgen1-json.h"

#include <limits.h>
#include <math.h>
#include <openssl/sha.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int key_order(const void *left, const void *right)
{
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

static bool utf8_codepoint(const unsigned char **cursor, const unsigned char *end, unsigned *code)
{
    unsigned lead = *(*cursor)++, remaining, minimum;
    if (lead >= 0xc2 && lead <= 0xdf) {
        remaining = 1; minimum = 0x80; lead &= 31;
    } else if (lead >= 0xe0 && lead <= 0xef) {
        remaining = 2; minimum = 0x800; lead &= 15;
    } else if (lead >= 0xf0 && lead <= 0xf4) {
        remaining = 3; minimum = 0x10000; lead &= 7;
    } else {
        return false;
    }
    if ((size_t)(end - *cursor) < remaining) return false;
    while (remaining--) {
        unsigned continuation = *(*cursor)++;
        if ((continuation & 0xc0) != 0x80) return false;
        lead = (lead << 6) | (continuation & 63);
    }
    if (lead < minimum || lead > 0x10ffff || (lead >= 0xd800 && lead <= 0xdfff)) return false;
    *code = lead;
    return true;
}

static bool json_unicode_escape(FILE *out, unsigned code)
{
    if (code <= 0xffff) return fprintf(out, "\\u%04x", code) >= 0;
    code -= 0x10000;
    return fprintf(out, "\\u%04x\\u%04x", 0xd800 + (code >> 10), 0xdc00 + (code & 1023)) >= 0;
}

static char *ascii_json(const unsigned char *data, size_t length, size_t *size)
{
    char *text = NULL;
    FILE *out = open_memstream(&text, size);
    if (!out) return NULL;
    const unsigned char *cursor = data, *start = data, *end = data + length;
    bool quoted = false, escaped = false, ok = true;
    while (ok && cursor < end) {
        if (*cursor >= 0x80) {
            unsigned code;
            size_t prefix = (size_t)(cursor - start);
            ok = quoted && !escaped && fwrite(start, 1, prefix, out) == prefix &&
                utf8_codepoint(&cursor, end, &code) && json_unicode_escape(out, code);
            start = cursor;
            continue;
        }
        unsigned byte = *cursor++;
        if (escaped) escaped = false;
        else if (quoted && byte == '\\') escaped = true;
        else if (byte == '"') quoted = !quoted;
    }
    if (ok) ok = fwrite(start, 1, (size_t)(end - start), out) == (size_t)(end - start);
    if (fclose(out) || !ok) {
        free(text);
        return NULL;
    }
    return text;
}

json_object *mgen1_parse_json_object(const void *data, size_t size, int depth)
{
    if (!data || !size || size > INT_MAX || memchr(data, '\0', size)) return NULL;
    const unsigned char *bytes = data;
    char *normalized = NULL;
    for (size_t i = 0; i < size; i++) {
        if (bytes[i] < 0x80) continue;
        normalized = ascii_json(bytes, size, &size);
        if (!normalized || size > INT_MAX) {
            free(normalized);
            return NULL;
        }
        data = normalized;
        break;
    }
    json_object *object = NULL;
    struct json_tokener *parser = json_tokener_new_ex(depth);
    if (parser) {
        json_tokener_set_flags(parser, JSON_TOKENER_STRICT);
        object = json_tokener_parse_ex(parser, data, (int)size);
        if (json_tokener_get_error(parser) != json_tokener_success || !json_object_is_type(object, json_type_object)) {
            json_object_put(object);
            object = NULL;
        }
        json_tokener_free(parser);
    }
    free(normalized);
    return object;
}

static bool string(FILE *out, const char *value, size_t length, bool utf8)
{
    const unsigned char *cursor = (const unsigned char *)value, *end = cursor + length;
    fputc('"', out);
    while(cursor < end) {
        const unsigned char *start = cursor;
        while(cursor < end && *cursor >= 32 && *cursor < 127 && *cursor != '"' && *cursor != '\\') ++cursor;
        if(cursor != start && fwrite(start,1,(size_t)(cursor-start),out)!=(size_t)(cursor-start)) return false;
        if(cursor==end) break;
        const unsigned char *encoded = cursor;
        unsigned code = *cursor;
        if(code >= 128) {
            if(!utf8_codepoint(&cursor,end,&code)) return false;
        } else ++cursor;
        if(utf8 && code>=128) {
            if(fwrite(encoded,1,(size_t)(cursor-encoded),out)!=(size_t)(cursor-encoded)) return false;
        } else if(code=='"' || code=='\\') { fputc('\\',out); fputc((int)code,out); }
        else if(code=='\b') fputs("\\b",out);
        else if(code=='\f') fputs("\\f",out);
        else if(code=='\n') fputs("\\n",out);
        else if(code=='\r') fputs("\\r",out);
        else if(code=='\t') fputs("\\t",out);
        else if(code < 32 || code >= 127) { if(!json_unicode_escape(out,code)) return false; }
        else fputc((int)code,out);
    }
    return fputc('"',out)!=EOF;
}

static bool floating(FILE *out, double value)
{
    if(!isfinite(value)) return false;
    if(signbit(value)) { fputc('-',out); value = -value; }
    if(value==0) return fputs("0.0",out)>=0;
    char text[64], digits[18];
    int precision;
    for(precision=1; precision<=17; ++precision) {
        snprintf(text,sizeof(text),"%.*e",precision-1,value);
        if(strtod(text,NULL)==value) break;
    }
    if(precision>17) return false;
    char *marker = strchr(text,'e');
    int exponent = atoi(marker+1), n = 0;
    for(char *p=text; p<marker; ++p) if(*p!='.') digits[n++]=*p;
    if(exponent < -4 || exponent >= 16) {
        fputc(digits[0],out);
        if(n>1) { fputc('.',out); fwrite(digits+1,1,(size_t)n-1,out); }
        fprintf(out,"e%+03d",exponent);
    } else {
        if(exponent<0) {
            fputs("0.",out);
            for(int i=-1; i>exponent; --i) fputc('0',out);
            fwrite(digits,1,(size_t)n,out);
        } else {
            for(int i=0; i<=exponent; ++i) fputc(i<n ? digits[i] : '0',out);
            fputc('.',out);
            if(n<=exponent+1) fputc('0',out);
            else fwrite(digits+exponent+1,1,(size_t)(n-exponent-1),out);
        }
    }
    return !ferror(out);
}

static bool serialize(FILE *out, json_object *value, bool sort_keys, bool utf8)
{
    switch(json_object_get_type(value)) {
    case json_type_null: return fputs("null",out)>=0;
    case json_type_boolean: return fputs(json_object_get_boolean(value)?"true":"false",out)>=0;
    case json_type_int: return fputs(json_object_to_json_string_ext(value,JSON_C_TO_STRING_PLAIN),out)>=0;
    case json_type_double: return floating(out,json_object_get_double(value));
    case json_type_string: return string(out,json_object_get_string(value),(size_t)json_object_get_string_len(value),utf8);
    case json_type_array:
        fputc('[',out);
        for(size_t i=0;i<json_object_array_length(value);++i) {
            if(i) fputc(',',out);
            if(!serialize(out,json_object_array_get_idx(value,i),sort_keys,utf8)) return false;
        }
        return fputc(']',out)!=EOF;
    case json_type_object: {
        size_t count = (size_t)json_object_object_length(value);
        const char **keys = count ? malloc(count * sizeof(*keys)) : NULL;
        if(count && !keys) return false;
        size_t n=0;
        json_object_object_foreach(value,key,item) { (void)item; keys[n++]=key; }
        if(sort_keys && n>1) qsort(keys,n,sizeof(*keys),key_order);
        fputc('{',out);
        bool ok=true;
        for(size_t i=0;ok && i<n;++i) {
            if(i) fputc(',',out);
            ok = string(out,keys[i],strlen(keys[i]),utf8) && fputc(':',out)!=EOF &&
                serialize(out,json_object_object_get(value,keys[i]),sort_keys,utf8);
        }
        free(keys);
        return ok && fputc('}',out)!=EOF;
    }
    }
    return false;
}

static char *encode(json_object *value, bool sort_keys, bool utf8)
{
    char *data=NULL;
    size_t size=0;
    FILE *out=open_memstream(&data,&size);
    if(!out) return NULL;
    bool ok=serialize(out,value,sort_keys,utf8);
    if(fclose(out)!=0 || !ok) { free(data); return NULL; }
    return data;
}

char *mgen1_canonical(json_object *value)
{
    return encode(value,true,false);
}

char *mgen1_canonical_utf8(json_object *value)
{
    return encode(value,true,true);
}

char *mgen1_ordered_json(json_object *value)
{
    return encode(value,false,false);
}

bool mgen1_sha256(const char *data, size_t size, char hex[65])
{
    unsigned char hash[SHA256_DIGEST_LENGTH];
    static const char digits[]="0123456789abcdef";
    if(!SHA256((const unsigned char *)data,size,hash)) return false;
    for(size_t i=0;i<sizeof(hash);++i) {
        hex[2*i]=digits[hash[i]>>4];
        hex[2*i+1]=digits[hash[i]&15];
    }
    hex[2*sizeof(hash)]=0;
    return true;
}

bool mgen1_digest(json_object *value, char hex[65])
{
    char *data=mgen1_canonical(value);
    if(!data) return false;
    bool ok=mgen1_sha256(data,strlen(data),hex);
    free(data);
    return ok;
}

bool mgen1_signal_digest(json_object *signal,char hex[65])
{
    const char *fields[]={"expression","side","role","weight","threshold"};
    json_object *key=json_object_new_array_ext(5);
    bool ok=key!=NULL;
    for(size_t i=0;ok && i<sizeof(fields)/sizeof(*fields);++i) {
        json_object *v=json_object_get(json_object_object_get(signal,fields[i]));
        ok=v && json_object_array_add(key,v)==0;
        if(!ok) json_object_put(v);
    }
    ok=ok && mgen1_digest(key,hex);
    json_object_put(key);
    return ok;
}
