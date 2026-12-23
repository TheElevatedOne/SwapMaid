set -l commands status clean watch
complete -c swapmaid -f
complete -c swapmaid -n "not __fish_seen_subcommand_from $commands" -a status -d "Show RAM and swap use and what a clean would do"
complete -c swapmaid -n "not __fish_seen_subcommand_from $commands" -a clean -d "Move swap back into RAM now"
complete -c swapmaid -n "not __fish_seen_subcommand_from $commands" -a watch -d "Keep running and clean when memory use has settled"
complete -c swapmaid -s n -l dry-run -d "Show what would be done, change nothing"
complete -c swapmaid -s c -l config -r -F -d "Read this file instead of /etc/swapmaid.conf"
complete -c swapmaid -s q -l quiet -d "Print errors only"
complete -c swapmaid -s h -l help -d "Print help"
complete -c swapmaid -s V -l version -d "Print the version"
