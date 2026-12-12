.text
    ud2                      # entering at the segment start is a binding error
.global fixture_error
.type fixture_error,@function
fixture_error:
    mov $-22, %eax
    ret
.size fixture_error, .-fixture_error
