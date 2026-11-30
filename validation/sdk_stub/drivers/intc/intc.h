#ifndef F101_STUB_INTC_H
#define F101_STUB_INTC_H
typedef void(interrupt_handler_t)(void *);
void irq_install_handler(int irq, interrupt_handler_t handle_irq, void *data);
int irq_enable(int irq_no);
#endif
