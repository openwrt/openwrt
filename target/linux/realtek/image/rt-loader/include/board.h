/*
 * rt-loader header
 * (c) 2025 Markus Stockhausen
 */

#ifndef _BOARD_H_
#define _BOARD_H_

enum soc_family {
	SOC_UNKNOWN,
	SOC_RTL838X,
	SOC_RTL839X,
	SOC_RTL930X,
	SOC_RTL931X,
};

struct gpio_chip;
const struct gpio_chip *board_get_gpio(void);
void board_detect_soc(void);
enum soc_family board_get_soc(void);
unsigned int board_get_memory(void);
void board_get_system(char *buffer, int len);
void board_panic(void);
void board_putchar(int ch, void *ctx);;

#endif  // _BOARD_H_
