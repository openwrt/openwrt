/*
 * Copyright (C) 2008 Felix Fietkau <nbd@nbd.name>
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef __EAD_CRYPT_H
#define __EAD_CRYPT_H

extern void ead_set_key(unsigned char *skey);
extern void ead_encrypt_message(struct ead_msg *msg, unsigned int len);
extern int ead_decrypt_message(struct ead_msg *msg);

#endif
