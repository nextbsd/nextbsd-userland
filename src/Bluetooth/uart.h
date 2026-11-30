/*
 * uart.h — controllers on a UART (H4), through the btuart helper.
 *
 * A UART controller has no kernel driver that becomes an
 * IOBluetoothHostController: the kernel only attaches the UART and publishes
 * what the device tree says about the chip under dev.uart.N.bluetooth
 * (nextbsd-kernel#445, the Raspberry Pi 5 family's onboard CYW43455). The
 * transport is userland's: /usr/libexec/btuart powers the chip, uploads its
 * patch RAM, switches to the fast speed and relays H4 packets between the
 * tty and a netgraph socket node, btuart<N> (nextbsd#765).
 *
 * bluetoothd finds such UARTs at start (they are SoC devices: they do not
 * come and go) and runs one btuart per UART as a supervised child
 * (child.c). btuart reports "ready btuart<N>" on a pipe once its node
 * exists; that is posted as an ordinary controller arrival (transport
 * "UART"), and adapter.c builds the same graph on it as on ng_ubt's node.
 * When btuart exits, a departure is posted and it is restarted with a
 * backoff.
 */
#ifndef _BLUETOOTHD_UART_H_
#define _BLUETOOTHD_UART_H_

#define	BTUART_PATH		"/usr/libexec/btuart"
#define	BTUART_MAX_UNITS	16

/* Registry IDs are small; UART controllers use this range. */
#define	BTUART_ENTRY_BASE	0xb7a0000000000000ULL

/* Find dev.uart.N.bluetooth and start a btuart for each. Main loop. */
void	uart_transport_start(void);

/* Stop every btuart (bluetoothd is exiting). */
void	uart_transport_stop(void);

#endif /* _BLUETOOTHD_UART_H_ */
