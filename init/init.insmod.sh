#!/vendor/bin/sh
#
# GKI 6.12 module loader for mt6893 (chopin).
# Same format and behaviour as the MediaTek GKI init.insmod.sh that lyriq
# ships as a vendor blob (proprietary-files.txt: vendor/bin/init.insmod.sh).
# Chopin's stock (4.14, non-GKI) vendor has no such script, so it lives here.
#
# init.insmod.<hardware>.cfg format, one action per line:
#   insmod|<path to .ko>
#   modprobe|<* or -b *>   load every module in modules.load of system_dlkm
#                          and vendor (/vendor/lib/modules -> /vendor_dlkm)
#   setprop|<property>     set <property> to 1
#   enable|<path>          write 1 to <path>
#

if [ $# -eq 1 ]; then
  cfg_file=$1
else
  exit 1
fi

if [ -f $cfg_file ]; then
  while IFS="|" read -r action arg
  do
    case $action in
      "insmod") insmod $arg ;;
      "setprop")
        times=1
        setprop $arg 1
        while [ "$?" -ne 0 ]
        do
          if [ $times -gt 128 ]; then
            break
          fi
          let times++
          setprop $arg 1
        done ;;
      "enable") echo 1 > $arg ;;
      "modprobe")
        insmod_arg=${arg}
        for partition in system_dlkm vendor
        do
          modules_dir_base="/${partition}/lib/modules"
          for modules_dir in ${modules_dir_base}/*/ ${modules_dir_base}
          do
            if [ ! -f "${modules_dir}/modules.load" ]; then
              continue
            fi
            case ${insmod_arg} in
              "-b *" | "-b")
                arg="-b $(cat ${modules_dir}/modules.load)" ;;
              "*" | "")
                arg="$(cat ${modules_dir}/modules.load)" ;;
            esac
            modprobe -a -d ${modules_dir} $arg
          done
        done
    esac
  done < $cfg_file
else
  exit 2
fi
