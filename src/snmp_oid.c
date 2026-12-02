#include "snmp_oid.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include <net-snmp/net-snmp-config.h>
#include <net-snmp/net-snmp-includes.h>

static int mib_initialized; // static flag per indicare se le MIB sono state inizializzate

// Inizializza le MIB SNMP dal percorso specificato. Restituisce 0 se successo, altrimenti -1
int snmp_oid_init(const char *mib_dir)
{
    if (mib_dir == NULL || mib_dir[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    DIR *directory = opendir(mib_dir);
    if (directory == NULL) {
        return -1;
    }
    closedir(directory);

    if (mib_initialized) {
        errno = EALREADY;
        return -1;
    }

    // imposta variabile d'ambiente MIBS su "ALL" per caricare tutte le MIB disponibili
    int env_status = setenv("MIBS", "ALL", 1);// 1 sovrascrive, la variabile esiste solo nel codice corrente
    if (env_status != 0) {
        return -1;
    }

    // inizializza le MIB di Net-SNMP
    netsnmp_init_mib();
    // aggiunge il percorso delle MIB e restituisce il numero di directory MIB aggiunte
    int mibdir_count = add_mibdir(mib_dir); 
    if (mibdir_count < 0) {
        errno = EIO;
        return -1;
    }
    // legge tutte le MIB aggiunte e costruisce l'albero delle MIB
    struct tree *mib_tree = read_all_mibs(); 
    if (mib_tree == NULL) {
        errno = ENOENT;
        return -1;
    }

    // imposta il formato degli OID a livello di libreria Net-SNMP
    int format_status = netsnmp_ds_set_int(
        NETSNMP_DS_LIBRARY_ID, // indica che stiamo impostando un'opzione a livello di libreria Net-SNMP
        NETSNMP_DS_LIB_OID_OUTPUT_FORMAT, // indica che stiamo impostando il formato di output degli OID
        NETSNMP_OID_OUTPUT_MODULE // indica che vogliamo il formato di output degli OID come modulo (nome simbolico)
    );
    if (format_status != SNMPERR_SUCCESS) {
        errno = EIO;
        return -1;
    }

    mib_initialized = 1;
    return 0;
}

int snmp_oid_translate(
    const char *input,
    snmp_oid_format_t output_format,
    char *output,
    size_t output_size
)
{
    if (input == NULL || output == NULL || output_size == 0 ||
        (output_format != SNMP_OID_TO_SYMBOLIC &&
         output_format != SNMP_OID_TO_NUMERIC)) {
        errno = EINVAL;
        return -1;
    }
    if (!mib_initialized) {
        errno = EPERM;
        return -1;
    }

    oid parsed_oid[MAX_OID_LEN];
    size_t parsed_oid_len = MAX_OID_LEN;
    oid *parse_result = snmp_parse_oid(input, parsed_oid, &parsed_oid_len);
    if (parse_result == NULL) {
        errno = ENOENT;
        return -1;
    }

    if (output_format == SNMP_OID_TO_SYMBOLIC) {
        int written = snprint_objid(
            output,
            output_size,
            parsed_oid,
            parsed_oid_len
        );
        if (written < 0 || (size_t)written >= output_size) {
            output[0] = '\0';
            errno = ENOSPC;
            return -1;
        }
        return 0;
    }

    size_t used = 0;
    for (size_t index = 0; index < parsed_oid_len; index++) {
        int written = snprintf(
            output + used,
            output_size - used,
            ".%lu",
            (unsigned long)parsed_oid[index]
        );
        if (written < 0 || (size_t)written >= output_size - used) {
            output[0] = '\0';
            errno = ENOSPC;
            return -1;
        }
        used += (size_t)written;
    }

    return 0;
}
