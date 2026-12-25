obj-m += cube_core.o
obj-m += cube_study.o

cube_study-objs := study_main.o study_pomodoro.o study_netfilter.o

all:
	make -C /lib/modules/$(shell uname -r)/build M=$(PWD) modules

clean:
	make -C /lib/modules/$(shell uname -r)/build M=$(PWD) clean

obj-m += cube_duck.o
