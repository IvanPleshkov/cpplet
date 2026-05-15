
// https://en.cppreference.com/w/cpp/types/add_pointer
template<class T> struct add_pointer { using type = typename remove_reference<T>::type*; };
template<class T> using add_pointer_t = typename add_pointer<T>::type;

// https://en.cppreference.com/w/cpp/types/remove_cvref
template<class T> struct remove_cvref { using type = remove_cv_t<remove_reference_t<T>>; };
template<class T> using remove_cvref_t = typename remove_cvref<T>::type;

// https://en.cppreference.com/w/cpp/types/aligned_storage
