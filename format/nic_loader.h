#ifndef _NIC_LOADER_H_
#define _NIC_LOADER_H_

#ifdef __cplusplus
extern "C" {
#endif

/* Registers the .nic reader (format/nic.c) with ffpic's file_ops. */
void NIC_init(void);

#ifdef __cplusplus
}
#endif

#endif /*_NIC_LOADER_H_*/
