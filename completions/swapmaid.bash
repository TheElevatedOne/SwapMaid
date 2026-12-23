_swapmaid() {
    local cur=${COMP_WORDS[COMP_CWORD]} prev=${COMP_WORDS[COMP_CWORD-1]} command="" word
    for word in "${COMP_WORDS[@]:1:COMP_CWORD-1}"; do
        case $word in
            status|clean|watch) command=$word ;;
        esac
    done
    if [[ $prev == -c || $prev == --config ]]; then
        COMPREPLY=($(compgen -f -- "$cur"))
    elif [[ $cur == -* ]]; then
        COMPREPLY=($(compgen -W "-n --dry-run -c --config -q --quiet -h --help -V --version" -- "$cur"))
    elif [[ -z $command ]]; then
        COMPREPLY=($(compgen -W "status clean watch" -- "$cur"))
    fi
}
complete -o filenames -F _swapmaid swapmaid
