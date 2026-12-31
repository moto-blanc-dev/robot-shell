# Inherit active robot-linux-compositor Wayland/XWayland environment for native Linux apps
# in terminals and SSH login sessions (never falls back to robot-wm's physical Wayland socket).
_robot_xdg_rt="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
_robot_comp_env="${ROBOT_LINUX_ENV_FILE:-${_robot_xdg_rt}/robot-linux-compositor.env}"
if [ -r "${_robot_comp_env}" ]; then
    export XDG_RUNTIME_DIR="${_robot_xdg_rt}"
    while IFS='=' read -r _rk _rv; do
        case "${_rk}" in
            ''|'#'*) continue ;;
        esac
        _rv="${_rv%\"}"
        _rv="${_rv#\"}"
        _rv="${_rv%\'}"
        _rv="${_rv#\'}"
        case "${_rk}" in
            WAYLAND_DISPLAY|DISPLAY|ROBOT_LINUX_WM_SOCKET)
                [ -n "${_rv}" ] && export "${_rk}=${_rv}"
                ;;
        esac
    done < "${_robot_comp_env}"
    export GDK_BACKEND="${GDK_BACKEND:-wayland,x11}"
    export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-wayland;xcb}"
    export QT_WAYLAND_DISABLE_WINDOWDECORATION="${QT_WAYLAND_DISABLE_WINDOWDECORATION:-1}"
    export SDL_VIDEODRIVER="${SDL_VIDEODRIVER:-wayland,x11}"
    export MOZ_ENABLE_WAYLAND="${MOZ_ENABLE_WAYLAND:-1}"
    export ELECTRON_OZONE_PLATFORM_HINT="${ELECTRON_OZONE_PLATFORM_HINT:-auto}"
    export _JAVA_AWT_WM_NONREPARENTING="${_JAVA_AWT_WM_NONREPARENTING:-1}"
    unset GTK_IM_MODULE QT_IM_MODULE QT_IM_MODULES SDL_IM_MODULE GLFW_IM_MODULE XMODIFIERS INPUT_METHOD IMSETTINGS_MODULE DefaultIMModule
fi
unset _robot_xdg_rt _robot_comp_env _rk _rv
